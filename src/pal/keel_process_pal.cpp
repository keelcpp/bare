#include "keel/process.h"
#include "keel/atomic.h"
#include "keel/bare/process.h"
#include "keel/bare/sched.h"
#include "keel/fs.h"
#include "keel/time.h"

#if defined(KEEL_FREESTANDING)

namespace keel {

namespace {
constinit Atomic<bool> g_interrupt_requested{false};
} // namespace

Result<ProcessOutput> process_run(ArrayRef<StringRef> argv,
                                  const ProcessOptions& opts,
                                  Allocator* alloc) {
    if (argv.empty() || argv[0].empty()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    bare::UserProcessSpawnOptions sopts{};
    sopts.cwd = opts.cwd;
    sopts.stdin_data = ByteRef(reinterpret_cast<const u8*>(opts.stdin_data.data()), opts.stdin_data.size());
    sopts.capture_stdout = opts.capture_stdout;
    sopts.capture_stderr = opts.capture_stderr;
    sopts.merge_stderr = opts.merge_stderr;
    sopts.max_output_bytes = opts.max_output_bytes;

    auto spawned = bare::process_spawn_file(argv[0], argv, sopts);
    if (spawned.is_err()) {
        return spawned.error();
    }
    void* handle = spawned.value();
    auto wait_res = bare::process_wait_for_ms(handle, opts.timeout_ms);
    if (wait_res.is_err()) {
        if (wait_res.error().code == ErrorCode::TimedOut) {
            keel::discard(bare::process_kill_handle(handle));
            keel::discard(bare::process_wait_for_ms(handle, 5000u));
        }
        bare::process_close_handle(handle);
        return wait_res.error();
    }
    auto out_res = bare::process_collect_output(handle, alloc);
    bare::process_close_handle(handle);
    if (out_res.is_err()) {
        return out_res.error();
    }
    return ProcessOutput{
        out_res.value().exit_code,
        keel::move(out_res.value().stdout_text),
        keel::move(out_res.value().stderr_text),
    };
}

Result<ProcessOutput> process_run_shell(StringRef, const ProcessOptions&, Allocator*) {
    return Error{ErrorCode::NotSupported, 0};
}

ChildProcess::~ChildProcess() noexcept {
    close_handle();
}

void ChildProcess::close_handle() noexcept {
    if (m_handle != 0u) {
        bare::process_close_handle(reinterpret_cast<void*>(m_handle));
        m_handle = 0u;
    }
}

Result<ChildProcess> ChildProcess::spawn(ArrayRef<StringRef> argv, const ProcessOptions& opts) {
    if (argv.empty() || argv[0].empty()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    bare::UserProcessSpawnOptions sopts{};
    sopts.cwd = opts.cwd;
    sopts.stdin_data = ByteRef(reinterpret_cast<const u8*>(opts.stdin_data.data()), opts.stdin_data.size());
    sopts.capture_stdout = opts.capture_stdout;
    sopts.capture_stderr = opts.capture_stderr;
    sopts.merge_stderr = opts.merge_stderr;
    sopts.max_output_bytes = opts.max_output_bytes;

    auto spawned = bare::process_spawn_file(argv[0], argv, sopts);
    if (spawned.is_err()) {
        return spawned.error();
    }
    ChildProcess cp{};
    cp.m_handle = reinterpret_cast<usize>(spawned.value());
    cp.m_pid = bare::process_handle_pid(spawned.value());
    return cp;
}

Result<Optional<i32>> ChildProcess::try_wait() noexcept {
    if (m_exited) return Optional<i32>(m_exit_code);
    if (m_handle == 0u) return Error{ErrorCode::InvalidArgument, 0};
    auto r = bare::process_try_wait(reinterpret_cast<void*>(m_handle));
    if (r.is_ok() && r.value().has_value()) {
        m_exit_code = r.value().value();
        m_exited = true;
    }
    return r;
}

Result<i32> ChildProcess::wait() noexcept {
    if (m_exited) return m_exit_code;
    if (m_handle == 0u) return Error{ErrorCode::InvalidArgument, 0};
    auto r = bare::process_wait_for_ms(reinterpret_cast<void*>(m_handle), 0u);
    if (r.is_ok()) {
        m_exit_code = r.value();
        m_exited = true;
    }
    return r;
}

Result<i32> ChildProcess::wait_for_ms(u64 timeout_ms) noexcept {
    if (m_exited) return m_exit_code;
    if (m_handle == 0u) return Error{ErrorCode::InvalidArgument, 0};
    auto r = bare::process_wait_for_ms(reinterpret_cast<void*>(m_handle), timeout_ms);
    if (r.is_ok()) {
        m_exit_code = r.value();
        m_exited = true;
    }
    return r;
}

Error ChildProcess::kill() noexcept {
    if (m_exited) return Error::ok();
    if (m_handle == 0u) return Error{ErrorCode::InvalidArgument, 0};
    return bare::process_kill_handle(reinterpret_cast<void*>(m_handle));
}

Result<Array<String>> process_args(Allocator* alloc) {
    Array<String> out(alloc ? alloc : default_allocator());
    return out;
}

void process_install_interrupt_handler() noexcept {}

bool process_interrupt_requested() noexcept {
    return g_interrupt_requested.load(MemoryOrder::Acquire);
}

void process_reset_interrupt() noexcept {
    g_interrupt_requested.store(false, MemoryOrder::Release);
}

Optional<String> process_which(StringRef program, Allocator* alloc) {
    if (program.empty()) return kNullOpt;
    if (fs_exists(program)) {
        return String::from(program, alloc);
    }
    return kNullOpt;
}

u64 process_id() noexcept {
    return 1u;
}

Optional<usize> thread_stack_remaining_bytes() noexcept {
    return kNullOpt;
}

ProcessMemoryInfo process_memory_info() noexcept {
    return ProcessMemoryInfo{};
}

u64 process_rss_bytes() noexcept {
    return 0u;
}

u64 process_cpu_time_ns() noexcept {
    return monotonic_ns();
}

Result<ProcessLock> ProcessLock::try_acquire(StringRef, LockScope) noexcept {
    return Error{ErrorCode::NotSupported, 0};
}

void ProcessLock::release() noexcept {
    m_handle = 0u;
}

} // namespace keel

#endif // KEEL_FREESTANDING
