#include "audiodevice_internal.h"
#include "keel/bare/cpu.h"
#include "keel/bare/sched.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/usb_audio.h"
#include "keel/bare/xhci.h"
#include "keel/format.h"
#include "keel/thread.h"
#include "keel/time.h"

namespace keel::audiodevice::detail {

namespace {

struct UsbAudioContext {
    Allocator* alloc = nullptr;
    Mutex cb_mutex;
    DeviceChangeCallback change_cb;
};

constexpr usize kMaxLiveAudioContexts = 8u;
constinit bare::IrqSpinLock g_ctx_reg_lock{};
constinit StaticArray<UsbAudioContext*, kMaxLiveAudioContexts> g_live_contexts{};
constinit bool g_hotplug_hook_installed = false;

void on_bare_usb_audio_hotplug(bool added, StringRef device_id) noexcept {
    StaticArray<UsbAudioContext*, kMaxLiveAudioContexts> snapshot{};
    usize count = 0u;
    {
        bare::IrqSpinLockGuard guard(g_ctx_reg_lock);
        for (usize i = 0u; i < kMaxLiveAudioContexts; ++i) {
            if (g_live_contexts[i]) {
                snapshot[count++] = g_live_contexts[i];
            }
        }
    }
    const DeviceEvent ev = added ? DeviceEvent::Added : DeviceEvent::Removed;
    for (usize i = 0u; i < count; ++i) {
        UsbAudioContext* ctx = snapshot[i];
        LockGuard<Mutex> lock(ctx->cb_mutex);
        if (ctx->change_cb) {
            ctx->change_cb(ev, device_id);
        }
    }
}

struct UsbAudioStream {
    Allocator* alloc = nullptr;
    StreamRuntime* rt = nullptr;
    bare::UsbAudioDevice* dev = nullptr;
    bool high_precision = false;
    u32 max_in_frames = 0u;
    u32 max_out_frames = 0u;
    PlanarF32Buffer in_f32;
    PlanarF32Buffer out_f32;
    PlanarF64Buffer in_f64;
    PlanarF64Buffer out_f64;
    PlanarFifo cap_fifo_f32;
    PlanarF64Fifo cap_fifo_f64;
    Atomic<bool> stop_flag{false};
    u64 rt_handle = 0u;
    bool has_rt_handle = false;
    Thread worker;
};

[[nodiscard]] DeviceInfo build_device_info(bare::UsbAudioDevice& dev,
                                           bool is_default,
                                           Allocator* alloc) {
    DeviceInfo info(alloc);
    info.id = String::from(dev.device_id(), alloc);
    info.name = String::from(dev.display_name(), alloc);
    info.backend = Backend::UsbAudio;
    info.input_channels = dev.max_input_channels();
    info.output_channels = dev.max_output_channels();
    info.duplex_channels = min(info.input_channels, info.output_channels);
    info.is_default_input = is_default && info.input_channels > 0u;
    info.is_default_output = is_default && info.output_channels > 0u;
    info.supports_exclusive = true;
    info.supports_loopback = false;
    info.preferred_sample_rate = 48000u;
    info.min_buffer_frames = 32u;
    info.max_buffer_frames = 4096u;
    info.preferred_buffer_frames = 256u;
    info.native_formats_mask = sample_format_bit(SampleFormat::U8) |
                               sample_format_bit(SampleFormat::I8) |
                               sample_format_bit(SampleFormat::I16) |
                               sample_format_bit(SampleFormat::I24) |
                               sample_format_bit(SampleFormat::I32) |
                               sample_format_bit(SampleFormat::F32) |
                               sample_format_bit(SampleFormat::F64);

    StaticArray<u32, bare::kUsbAudioMaxRates> rates{};
    const usize n_rates = dev.collect_sample_rates(rates.as_mut_ref());
    for (usize i = 0u; i < n_rates; ++i) {
        info.sample_rates.push_back(rates[i]);
    }

    info.input_channel_info.reserve(info.input_channels);
    for (u32 c = 0u; c < info.input_channels; ++c) {
        ChannelInfo ci(alloc);
        ci.index = c;
        ci.group = c / 8u;
        ci.is_input = true;
        const StringRef custom = dev.channel_name(true, c, info.input_channels);
        ci.name = custom.empty() ? format_alloc(alloc, "USB In {}", c + 1u)
                                 : String::from(custom, alloc);
        info.input_channel_info.push_back(move(ci));
    }

    info.output_channel_info.reserve(info.output_channels);
    for (u32 c = 0u; c < info.output_channels; ++c) {
        ChannelInfo ci(alloc);
        ci.index = c;
        ci.group = c / 8u;
        ci.is_input = false;
        const StringRef custom = dev.channel_name(false, c, info.output_channels);
        ci.name = custom.empty() ? format_alloc(alloc, "USB Out {}", c + 1u)
                                 : String::from(custom, alloc);
        info.output_channel_info.push_back(move(ci));
    }
    return info;
}

[[nodiscard]] StreamStatus to_stream_status(const bare::UsbAudioPumpStatus& st) noexcept {
    StreamStatus s = StreamStatus::None;
    if (st.input_overflow) s |= StreamStatus::InputOverflow;
    if (st.output_underflow) s |= StreamStatus::OutputUnderflow;
    if (st.clock_drift) s |= StreamStatus::ClockDrift;
    if (st.device_error) s |= StreamStatus::DeviceLost;
    return s;
}

Result<void*> usbaudio_create_context(Allocator* alloc) {
    if (bare::usb_audio_device_count() == 0u && !bare::usb_audio_is_bus_attached()) {
        return Error(ErrorCode::NotFound);
    }
    void* mem = alloc->try_alloc_bytes(sizeof(UsbAudioContext), alignof(UsbAudioContext));
    if (!mem) return Error(ErrorCode::Overflow);
    auto* ctx = ::new (mem) UsbAudioContext{};
    ctx->alloc = alloc;
    bool need_hook = false;
    {
        bare::IrqSpinLockGuard guard(g_ctx_reg_lock);
        for (usize i = 0u; i < kMaxLiveAudioContexts; ++i) {
            if (!g_live_contexts[i]) {
                g_live_contexts[i] = ctx;
                break;
            }
        }
        if (!g_hotplug_hook_installed) {
            g_hotplug_hook_installed = true;
            need_hook = true;
        }
    }
    if (need_hook) {
        bare::usb_audio_set_hotplug_listener(&on_bare_usb_audio_hotplug);
    }
    return static_cast<void*>(ctx);
}

void usbaudio_destroy_context(void* raw_ctx, Allocator* alloc) {
    if (!raw_ctx) return;
    auto* ctx = static_cast<UsbAudioContext*>(raw_ctx);
    {
        bare::IrqSpinLockGuard guard(g_ctx_reg_lock);
        for (usize i = 0u; i < kMaxLiveAudioContexts; ++i) {
            if (g_live_contexts[i] == ctx) {
                g_live_contexts[i] = nullptr;
            }
        }
    }
    ctx->~UsbAudioContext();
    alloc->free_bytes(ctx, sizeof(UsbAudioContext), alignof(UsbAudioContext));
}

Result<Array<DeviceInfo>> usbaudio_enumerate_devices(void* /*ctx*/, Allocator* alloc) {
    Array<DeviceInfo> out(alloc);
    const usize count = bare::usb_audio_device_count();
    out.reserve(count);
    for (usize i = 0u; i < count; ++i) {
        if (bare::UsbAudioDevice* dev = bare::usb_audio_device_at(i)) {
            out.push_back(build_device_info(*dev, i == 0u, alloc));
        }
    }
    return out;
}

Error usbaudio_set_device_change_callback(void* raw_ctx, DeviceChangeCallback cb) {
    auto* ctx = static_cast<UsbAudioContext*>(raw_ctx);
    LockGuard<Mutex> lock(ctx->cb_mutex);
    ctx->change_cb = move(cb);
    return Error::ok();
}

Result<void*> usbaudio_open_stream(void* /*raw_ctx*/, StreamRuntime* rt, const StreamConfig& cfg) {
    if (cfg.input.channels > 0u && cfg.output.channels > 0u &&
        !cfg.input.device_id.empty() && !cfg.output.device_id.empty() &&
        cfg.input.device_id != cfg.output.device_id) {
        return Error(ErrorCode::InvalidArgument);
    }
    StringRef target_id = !cfg.output.device_id.empty() ? cfg.output.device_id : cfg.input.device_id;
    bare::UsbAudioDevice* dev = bare::usb_audio_find_device(target_id);
    if (!dev) {
        return Error(ErrorCode::NotFound);
    }
    if (cfg.input.channels > 0u &&
        cfg.input.first_channel + cfg.input.channels > dev->max_input_channels()) {
        return Error(ErrorCode::OutOfRange);
    }
    if (cfg.output.channels > 0u &&
        cfg.output.first_channel + cfg.output.channels > dev->max_output_channels()) {
        return Error(ErrorCode::OutOfRange);
    }

    const bool hi_prec = rt->wants_f64_pipeline();
    bare::UsbAudioStreamConfig ucfg{};
    ucfg.sample_rate = cfg.sample_rate;
    ucfg.input_channels = cfg.input.channels;
    ucfg.input_first_channel = cfg.input.first_channel;
    ucfg.output_channels = cfg.output.channels;
    ucfg.output_first_channel = cfg.output.first_channel;
    ucfg.prefer_high_precision = hi_prec;

    const Error oerr = dev->open_stream(ucfg);
    if (oerr.is_err()) {
        return oerr;
    }

    const u32 max_in = (cfg.input.channels > 0u) ? max(dev->max_frames_per_packet(true), 64u) : 0u;
    const u32 max_out = (cfg.output.channels > 0u) ? max(dev->max_frames_per_packet(false), 64u) : 0u;
    const u32 max_hw = max(max(max_in, max_out), cfg.buffer_frames);
    if (!rt->prepare_buffers(max_hw)) {
        dev->close_stream();
        return Error(ErrorCode::Overflow);
    }
    rt->input_latency_frames.store(cfg.input.channels > 0u ? (cfg.buffer_frames + dev->target_queue_frames(true)) : 0u,
                                   MemoryOrder::Relaxed);
    rt->output_latency_frames.store(cfg.output.channels > 0u ? (cfg.buffer_frames + dev->target_queue_frames(false)) : 0u,
                                    MemoryOrder::Relaxed);

    Allocator* alloc = rt->alloc;
    void* mem = alloc->try_alloc_bytes(sizeof(UsbAudioStream), alignof(UsbAudioStream));
    if (!mem) {
        dev->close_stream();
        return Error(ErrorCode::Overflow);
    }
    auto* s = ::new (mem) UsbAudioStream{};
    s->alloc = alloc;
    s->rt = rt;
    s->dev = dev;
    s->high_precision = hi_prec;
    s->max_in_frames = max_in;
    s->max_out_frames = max_out;

    bool ok = true;
    const bool is_duplex = (cfg.input.channels > 0u && cfg.output.channels > 0u);
    const u32 cap_fifo_frames = max(max_hw * 8u, 1024u);
    if (hi_prec) {
        if (cfg.input.channels > 0u) ok = ok && s->in_f64.init(cfg.input.channels, max_hw, alloc);
        if (cfg.output.channels > 0u) ok = ok && s->out_f64.init(cfg.output.channels, max_hw, alloc);
        if (is_duplex) ok = ok && s->cap_fifo_f64.init(cfg.input.channels, cap_fifo_frames, alloc);
    } else {
        if (cfg.input.channels > 0u) ok = ok && s->in_f32.init(cfg.input.channels, max_hw, alloc);
        if (cfg.output.channels > 0u) ok = ok && s->out_f32.init(cfg.output.channels, max_hw, alloc);
        if (is_duplex) ok = ok && s->cap_fifo_f32.init(cfg.input.channels, cap_fifo_frames, alloc);
    }
    if (!ok) {
        dev->close_stream();
        s->~UsbAudioStream();
        alloc->free_bytes(s, sizeof(UsbAudioStream), alignof(UsbAudioStream));
        return Error(ErrorCode::Overflow);
    }
    return static_cast<void*>(s);
}

void usbaudio_rt_worker_entry(void* arg) noexcept {
    auto* s = static_cast<UsbAudioStream*>(arg);
    while (!s->stop_flag.load(MemoryOrder::Acquire)) {
        // Snapshot xHCI IRQ sequence BEFORE polling completions so no wakeup edge is missed.
        bare::XhciController* xhci = s->dev ? s->dev->controller() : nullptr;
        u32 seen_seq = xhci ? xhci->current_irq_seq() : 0u;

        bare::UsbAudioPumpStatus pst{};
        s->dev->service_feedback_and_clock_capture(pst);
        if (pst.device_error) {
            s->stop_flag.store(true, MemoryOrder::Release);
            s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
            break;
        }
        bool did_work = false;

        if (s->rt->input_channels > 0u && s->rt->output_channels == 0u) {
            if (s->high_precision) {
                while (s->dev->poll_completed_in(
                    nullptr, s->in_f64.planes, s->rt->input_channels, s->max_in_frames, pst)) {
                    did_work = true;
                    const CallbackResult r = s->rt->process_hardware_f64_planar(
                        s->in_f64.planes, nullptr, pst.in_frames, to_stream_status(pst), monotonic_ns());
                    if (r != CallbackResult::Continue) {
                        s->stop_flag.store(true, MemoryOrder::Release);
                        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
                        break;
                    }
                    pst = bare::UsbAudioPumpStatus{};
                }
            } else {
                while (s->dev->poll_completed_in(
                    s->in_f32.planes, nullptr, s->rt->input_channels, s->max_in_frames, pst)) {
                    did_work = true;
                    const CallbackResult r = s->rt->process_hardware_f32_planar(
                        s->in_f32.planes, nullptr, pst.in_frames, to_stream_status(pst), monotonic_ns());
                    if (r != CallbackResult::Continue) {
                        s->stop_flag.store(true, MemoryOrder::Release);
                        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
                        break;
                    }
                    pst = bare::UsbAudioPumpStatus{};
                }
            }
        } else if (s->rt->output_channels > 0u) {
            auto drain_capture = [&]() noexcept {
                if (s->rt->input_channels == 0u) return;
                if (s->high_precision) {
                    while (s->dev->poll_completed_in(
                        nullptr, s->in_f64.planes, s->rt->input_channels, s->max_in_frames, pst)) {
                        if (pst.in_frames > 0u) {
                            const u32 pushed = s->cap_fifo_f64.push(s->in_f64.planes, pst.in_frames);
                            if (pushed < pst.in_frames) pst.input_overflow = true;
                        }
                        did_work = true;
                    }
                } else {
                    while (s->dev->poll_completed_in(
                        s->in_f32.planes, nullptr, s->rt->input_channels, s->max_in_frames, pst)) {
                        if (pst.in_frames > 0u) {
                            const u32 pushed = s->cap_fifo_f32.push(s->in_f32.planes, pst.in_frames);
                            if (pushed < pst.in_frames) pst.input_overflow = true;
                        }
                        did_work = true;
                    }
                }
            };

            drain_capture();
            for (u32 iter = 0u; iter < 48u; ++iter) {
                if (s->stop_flag.load(MemoryOrder::Acquire)) break;
                const u32 out_frames = s->dev->next_out_slot_frames(pst);
                if (out_frames == 0u) break;
                did_work = true;
                drain_capture();

                if (s->rt->input_channels > 0u) {
                    if (s->high_precision) {
                        const u32 popped = s->cap_fifo_f64.pop(s->in_f64.planes, out_frames);
                        if (popped < out_frames) {
                            for (u32 c = 0u; c < s->rt->input_channels; ++c) {
                                mem_zero(s->in_f64.planes[c] + popped,
                                         as<usize>(out_frames - popped) * sizeof(f64));
                            }
                        }
                    } else {
                        const u32 popped = s->cap_fifo_f32.pop(s->in_f32.planes, out_frames);
                        if (popped < out_frames) {
                            for (u32 c = 0u; c < s->rt->input_channels; ++c) {
                                mem_zero(s->in_f32.planes[c] + popped,
                                         as<usize>(out_frames - popped) * sizeof(f32));
                            }
                        }
                    }
                }

                CallbackResult r = CallbackResult::Continue;
                if (s->high_precision) {
                    r = s->rt->process_hardware_f64_planar(
                        s->rt->input_channels > 0u ? s->in_f64.planes : nullptr,
                        s->out_f64.planes,
                        out_frames,
                        to_stream_status(pst),
                        monotonic_ns());
                    keel::discard(s->dev->submit_out_slot(
                        nullptr, s->out_f64.planes, s->rt->output_channels, out_frames, pst));
                } else {
                    r = s->rt->process_hardware_f32_planar(
                        s->rt->input_channels > 0u ? s->in_f32.planes : nullptr,
                        s->out_f32.planes,
                        out_frames,
                        to_stream_status(pst),
                        monotonic_ns());
                    keel::discard(s->dev->submit_out_slot(
                        s->out_f32.planes, nullptr, s->rt->output_channels, out_frames, pst));
                }
                if (r != CallbackResult::Continue) {
                    s->stop_flag.store(true, MemoryOrder::Release);
                    s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
                    break;
                }
                pst = bare::UsbAudioPumpStatus{};
            }
        }

        if (!did_work && !s->stop_flag.load(MemoryOrder::Acquire)) {
            if (xhci) {
                const u64 wait_ns = xhci->is_irq_enabled() ? u64{2000000} : u64{250000};
                xhci->wait_for_event(seen_seq, wait_ns);
            } else {
                sleep_ns(u64{250000});
            }
        }
    }
}

Error usbaudio_start_stream(void* raw_stream) {
    auto* s = static_cast<UsbAudioStream*>(raw_stream);
    s->rt->reset_rt_state();
    s->cap_fifo_f32.clear();
    s->cap_fifo_f64.clear();
    const Error serr = s->dev->start_stream();
    if (serr.is_err()) {
        return serr;
    }
    s->stop_flag.store(false, MemoryOrder::Release);
    s->rt->state.store(StreamState::Running, MemoryOrder::Release);

    if (bare::sched_is_active()) {
        bare::XhciController* xhci = s->dev ? s->dev->controller() : nullptr;
        const u32 default_cpu = (bare::online_cpu_count() > 1u) ? (bare::online_cpu_count() - 1u) : 0u;
        const u32 target_cpu = (xhci && xhci->is_irq_enabled()) ? xhci->irq_target_cpu() : default_cpu;

        bare::SchedThreadOptions opts{};
        opts.name = StringRef("keel_usbaudio_rt");
        opts.stack_pages = 16u;
        opts.priority = bare::SchedPriority::RealTime;
        opts.cpu_affinity_mask = u64{1} << target_cpu;
        auto hr = bare::sched_spawn_thread_ex(&usbaudio_rt_worker_entry, s, opts);
        if (hr.is_err()) {
            s->dev->stop_stream();
            s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
            return hr.error();
        }
        s->rt_handle = hr.value();
        s->has_rt_handle = true;
        return Error::ok();
    }

    auto thr_r = Thread::spawn(
        [s]() { usbaudio_rt_worker_entry(s); },
        "keel_usbaudio_rt",
        s->alloc);
    if (thr_r.is_err()) {
        s->dev->stop_stream();
        s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
        return thr_r.error();
    }
    s->worker = move(thr_r.value());
    return Error::ok();
}

Error usbaudio_stop_stream(void* raw_stream) {
    auto* s = static_cast<UsbAudioStream*>(raw_stream);
    s->rt->state.store(StreamState::Stopping, MemoryOrder::Release);
    s->stop_flag.store(true, MemoryOrder::Release);
    if (bare::XhciController* xhci = s->dev ? s->dev->controller() : nullptr) {
        xhci->wake_event_waiters();
    }
    if (s->has_rt_handle) {
        keel::discard(bare::sched_join_thread(s->rt_handle));
        s->rt_handle = 0u;
        s->has_rt_handle = false;
    } else if (s->worker.joinable()) {
        s->worker.join();
    }
    s->dev->stop_stream();
    s->rt->state.store(StreamState::Stopped, MemoryOrder::Release);
    return Error::ok();
}

void usbaudio_close_stream(void* raw_stream, Allocator* alloc) {
    if (!raw_stream) return;
    auto* s = static_cast<UsbAudioStream*>(raw_stream);
    keel::discard(usbaudio_stop_stream(s));
    s->dev->close_stream();
    s->~UsbAudioStream();
    alloc->free_bytes(s, sizeof(UsbAudioStream), alignof(UsbAudioStream));
}

constexpr BackendOps kUsbAudioBackendOps = {
    Backend::UsbAudio,
    &usbaudio_create_context,
    &usbaudio_destroy_context,
    &usbaudio_enumerate_devices,
    &usbaudio_set_device_change_callback,
    nullptr,
    &usbaudio_open_stream,
    &usbaudio_start_stream,
    &usbaudio_stop_stream,
    &usbaudio_stop_stream,
    &usbaudio_close_stream,
    nullptr,
};

} // namespace

const BackendOps* get_usbaudio_backend() noexcept {
    return &kUsbAudioBackendOps;
}

} // namespace keel::audiodevice::detail
