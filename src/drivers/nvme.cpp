#include "keel/bare/nvme.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING)

namespace {

constexpr u16 kMaxQueueDepth = 16u;
constexpr usize kBouncePages = 8u;
constexpr usize kBounceBytes = kBouncePages * kPageSize; // 32 KiB
constexpr usize kDmaPages = 5u + kBouncePages;           // ASQ, ACQ, IOSQ, IOCQ, Identify/PRP-list, 8x data

// DMA page offsets inside m_dma:
constexpr usize kAsqOff = 0u * kPageSize;
constexpr usize kAcqOff = 1u * kPageSize;
constexpr usize kIosqOff = 2u * kPageSize;
constexpr usize kIocqOff = 3u * kPageSize;
constexpr usize kIdentOff = 4u * kPageSize;
constexpr usize kPrpListOff = 4u * kPageSize; // Safe to reuse page 4 after init Identify finishes.
constexpr usize kBounceOff = 5u * kPageSize;

// NVMe register offsets (BAR0).
constexpr usize kRegCap = 0x00u;
constexpr usize kRegCc = 0x14u;
constexpr usize kRegCsts = 0x1Cu;
constexpr usize kRegAqa = 0x24u;
constexpr usize kRegAsq = 0x28u;
constexpr usize kRegAcq = 0x30u;
constexpr usize kRegDoorbellBase = 0x1000u;

struct NvmeSqe {
    u32 cdw0;
    u32 nsid;
    u32 cdw2;
    u32 cdw3;
    u64 mptr;
    u64 prp1;
    u64 prp2;
    u32 cdw10;
    u32 cdw11;
    u32 cdw12;
    u32 cdw13;
    u32 cdw14;
    u32 cdw15;
};
static_assert(sizeof(NvmeSqe) == 64u, "NVMe SQE must be 64 bytes");

struct NvmeCqe {
    u32 dw0;
    u32 dw1;
    u16 sq_head;
    u16 sq_id;
    u16 cid;
    u16 status;
};
static_assert(sizeof(NvmeCqe) == 16u, "NVMe CQE must be 16 bytes");

[[nodiscard]] u64 read_le64(const u8* p) noexcept {
    u64 v = 0u;
    for (usize i = 0u; i < 8u; ++i) {
        v |= as<u64>(p[i]) << (i * 8u);
    }
    return v;
}

} // namespace

NvmeDevice::~NvmeDevice() noexcept {
    shutdown();
}

u32 NvmeDevice::reg32(usize off) const noexcept {
    return *reinterpret_cast<const volatile u32*>(m_bar0 + off);
}

void NvmeDevice::write_reg32(usize off, u32 val) const noexcept {
    *reinterpret_cast<volatile u32*>(m_bar0 + off) = val;
}

void NvmeDevice::write_reg64(usize off, u64 val) const noexcept {
    write_reg32(off, as<u32>(val & 0xFFFFFFFFULL));
    write_reg32(off + 4u, as<u32>(val >> 32));
}

Error NvmeDevice::wait_ready(bool expect_ready) const noexcept {
    const u32 target = expect_ready ? 1u : 0u;
    for (u64 spins = 0u; spins < 50000000ULL; ++spins) {
        const u32 csts = reg32(kRegCsts);
        if ((csts & 2u) != 0u) {
            return Error{ErrorCode::IoError, as<i32>(csts)}; // CFS (fatal status)
        }
        if ((csts & 1u) == target) {
            return Error::ok();
        }
        cpu_relax();
    }
    return Error{ErrorCode::TimedOut, 0};
}

void NvmeDevice::encode_prps(u64 data_phys, usize byte_len, u64& prp1, u64& prp2) noexcept {
    prp1 = data_phys;
    if (byte_len <= kPageSize) {
        prp2 = 0u;
        return;
    }
    if (byte_len <= 2u * kPageSize) {
        prp2 = data_phys + as<u64>(kPageSize);
        return;
    }
    auto* prp_list = reinterpret_cast<u64*>(m_dma.virt() + kPrpListOff);
    const usize extra_pages = (byte_len + kPageSize - 1u) / kPageSize - 1u;
    for (usize i = 0u; i < extra_pages; ++i) {
        prp_list[i] = data_phys + as<u64>(i + 1u) * as<u64>(kPageSize);
    }
    prp2 = m_dma.phys() + as<u64>(kPrpListOff);
}

Error NvmeDevice::submit_cmd_locked(bool is_admin, const void* sqe_64, u32* out_dw0) noexcept {
    u8* base = m_dma.virt();
    const u16 qid = is_admin ? 0u : 1u;
    u16& tail = is_admin ? m_asq_tail : m_iosq_tail;
    u16& head = is_admin ? m_acq_head : m_iocq_head;
    u8& phase = is_admin ? m_acq_phase : m_iocq_phase;
    u16& cid_seq = is_admin ? m_admin_cid : m_io_cid;

    auto* sq = reinterpret_cast<NvmeSqe*>(base + (is_admin ? kAsqOff : kIosqOff));
    auto* cq = reinterpret_cast<NvmeCqe*>(base + (is_admin ? kAcqOff : kIocqOff));

    NvmeSqe cmd{};
    mem_copy(&cmd, sqe_64, sizeof(NvmeSqe));
    const u16 cid = cid_seq++;
    if (cid_seq == 0u) cid_seq = 1u;
    cmd.cdw0 = (cmd.cdw0 & 0x0000FFFFu) | (as<u32>(cid) << 16);

    sq[tail] = cmd;
    dma_wmb();

    tail = as<u16>((tail + 1u) % m_queue_depth);
    const usize sq_db = kRegDoorbellBase + as<usize>(2u * qid) * as<usize>(m_doorbell_stride);
    write_reg32(sq_db, tail);

    volatile const NvmeCqe* slot = &cq[head];
    u64 spins = 0u;
    for (;;) {
        const u16 status_raw = slot->status;
        if ((status_raw & 1u) == phase) {
            break;
        }
        cpu_relax();
        if (++spins > 50000000ULL) {
            return Error{ErrorCode::TimedOut, 0};
        }
    }
    dma_rmb();

    const u32 dw0 = slot->dw0;
    const u16 status_field = as<u16>(slot->status >> 1);
    const u16 got_cid = slot->cid;

    head = as<u16>(head + 1u);
    if (head == m_queue_depth) {
        head = 0u;
        phase = as<u8>(phase ^ 1u);
    }
    const usize cq_db = kRegDoorbellBase + as<usize>(2u * qid + 1u) * as<usize>(m_doorbell_stride);
    write_reg32(cq_db, head);

    if (out_dw0) *out_dw0 = dw0;
    if (got_cid != cid || status_field != 0u) {
        return Error{ErrorCode::IoError, as<i32>(status_field)};
    }
    return Error::ok();
}

void NvmeDevice::shutdown() noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (m_bar0 && m_initialized) {
        const u32 cc = reg32(kRegCc);
        if ((cc & 1u) != 0u) {
            write_reg32(kRegCc, cc & ~1u);
            keel::discard(wait_ready(false));
        }
    }
    m_dma.reset();
    m_bar0 = nullptr;
    m_block_count = 0u;
    m_block_size = 512u;
    m_initialized = false;
}

Error NvmeDevice::init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept {
    shutdown();
    LockGuard<Mutex> lk(m_mu);
    if (dev.class_code != 0x01u || dev.subclass != 0x08u || dev.prog_if != 0x02u) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (!dev.bars[0].is_mmio || dev.bars[0].phys_addr == 0u || dev.bars[0].size < 0x2000u) {
        return Error{ErrorCode::IoError, 0};
    }

    bus.enable_bus_master_mmio(dev.bdf);

    const usize map_len = (dev.bars[0].size > 0x10000ULL) ? 0x10000u : as<usize>(dev.bars[0].size);
    auto map_res = mmu_map_mmio(dev.bars[0].phys_addr, map_len);
    if (map_res.is_err()) {
        return map_res.error();
    }
    m_bar0 = static_cast<u8*>(map_res.value());

    const u64 cap = as<u64>(reg32(kRegCap)) | (as<u64>(reg32(kRegCap + 4u)) << 32);
    const u32 mqes = as<u32>(cap & 0xFFFFULL);
    const u32 dstrd = as<u32>((cap >> 32) & 0x0FULL);
    const u8 css = as<u8>((cap >> 37) & 0xFFULL);
    const u32 mpsmin = as<u32>((cap >> 48) & 0x0FULL);
    if (mqes < 1u || mpsmin != 0u || (css & 0x01u) == 0u) {
        m_bar0 = nullptr;
        return Error{ErrorCode::NotSupported, 0};
    }
    m_queue_depth = ((mqes + 1u) < as<u32>(kMaxQueueDepth)) ? as<u16>(mqes + 1u) : kMaxQueueDepth;
    m_doorbell_stride = 4u << dstrd;

    // 1. Disable controller and wait until CSTS.RDY == 0.
    write_reg32(kRegCc, reg32(kRegCc) & ~1u);
    Error err = wait_ready(false);
    if (err.is_err()) {
        m_bar0 = nullptr;
        return err;
    }

    // 2. Allocate contiguous DMA rings, Identify/PRP page, and 32 KiB bounce buffer.
    auto dma_res = DmaBuffer::alloc(pages, kDmaPages, 1u);
    if (dma_res.is_err()) {
        m_bar0 = nullptr;
        return dma_res.error();
    }
    m_dma = keel::move(dma_res.value());
    m_asq_tail = 0u;
    m_acq_head = 0u;
    m_acq_phase = 1u;
    m_admin_cid = 1u;
    m_iosq_tail = 0u;
    m_iocq_head = 0u;
    m_iocq_phase = 1u;
    m_io_cid = 1u;

    // 3. Configure Admin Queue Attributes & Base Addresses.
    const u32 aqa = (as<u32>(m_queue_depth - 1u) << 16) | as<u32>(m_queue_depth - 1u);
    write_reg32(kRegAqa, aqa);
    write_reg64(kRegAsq, m_dma.phys() + as<u64>(kAsqOff));
    write_reg64(kRegAcq, m_dma.phys() + as<u64>(kAcqOff));

    // 4. Enable controller: IOSQES=6 (64B), IOCQES=4 (16B), MPS=0 (4KiB), CSS=0 (NVM), EN=1.
    const u32 cc = (u32{4u} << 20) | (u32{6u} << 16) | 1u;
    write_reg32(kRegCc, cc);
    err = wait_ready(true);
    if (err.is_err()) {
        m_dma.reset();
        m_bar0 = nullptr;
        return err;
    }
    m_initialized = true;

    // 5. Identify Controller (CNS = 1).
    u8* ident = m_dma.virt() + kIdentOff;
    mem_zero(ident, kPageSize);
    NvmeSqe id_ctrl{};
    id_ctrl.cdw0 = 0x06u; // Admin Identify
    id_ctrl.prp1 = m_dma.phys() + as<u64>(kIdentOff);
    id_ctrl.cdw10 = 1u;   // CNS = Identify Controller
    err = submit_cmd_locked(true, &id_ctrl);
    if (err.is_err()) {
        m_dma.reset();
        m_bar0 = nullptr;
        m_initialized = false;
        return err;
    }

    // 6. Identify Namespace 1 (NSID = 1, CNS = 0).
    mem_zero(ident, kPageSize);
    NvmeSqe id_ns{};
    id_ns.cdw0 = 0x06u;
    id_ns.nsid = 1u;
    id_ns.prp1 = m_dma.phys() + as<u64>(kIdentOff);
    id_ns.cdw10 = 0u; // CNS = Identify Namespace
    err = submit_cmd_locked(true, &id_ns);
    if (err.is_err()) {
        m_dma.reset();
        m_bar0 = nullptr;
        m_initialized = false;
        return err;
    }

    const u64 nsze = read_le64(ident + 0u);
    const u8 nlbaf = ident[25];
    const u8 flbas = ident[26];
    const usize lba_fmt_idx = as<usize>((flbas & 0x0Fu) | ((flbas & 0x60u) >> 1));
    if (lba_fmt_idx > as<usize>(nlbaf) || lba_fmt_idx >= 64u) {
        write_reg32(kRegCc, reg32(kRegCc) & ~1u);
        keel::discard(wait_ready(false));
        m_dma.reset();
        m_bar0 = nullptr;
        m_initialized = false;
        return Error{ErrorCode::NotSupported, 0};
    }
    const usize lbaf_off = 128u + lba_fmt_idx * 4u;
    const u16 ms = as<u16>(ident[lbaf_off]) | as<u16>(as<u16>(ident[lbaf_off + 1u]) << 8);
    const u8 lbads = ident[lbaf_off + 2u];
    if (ms != 0u || lbads < 9u || lbads > 12u) {
        write_reg32(kRegCc, reg32(kRegCc) & ~1u);
        keel::discard(wait_ready(false));
        m_dma.reset();
        m_bar0 = nullptr;
        m_initialized = false;
        return Error{ErrorCode::NotSupported, 0};
    }
    const u32 lba_bytes = u32{1u} << lbads;
    if (nsze == 0u) {
        write_reg32(kRegCc, reg32(kRegCc) & ~1u);
        keel::discard(wait_ready(false));
        m_dma.reset();
        m_bar0 = nullptr;
        m_initialized = false;
        return Error{ErrorCode::IoError, 0};
    }

    // 7. Create I/O Completion Queue 1 (opcode 0x05).
    NvmeSqe create_cq{};
    create_cq.cdw0 = 0x05u;
    create_cq.prp1 = m_dma.phys() + as<u64>(kIocqOff);
    create_cq.cdw10 = (as<u32>(m_queue_depth - 1u) << 16) | 1u; // QSIZE | QID=1
    create_cq.cdw11 = 1u;                                       // PC=1 (physically contiguous)
    err = submit_cmd_locked(true, &create_cq);
    if (err.is_err()) {
        m_dma.reset();
        m_bar0 = nullptr;
        m_initialized = false;
        return err;
    }

    // 8. Create I/O Submission Queue 1 (opcode 0x01).
    NvmeSqe create_sq{};
    create_sq.cdw0 = 0x01u;
    create_sq.prp1 = m_dma.phys() + as<u64>(kIosqOff);
    create_sq.cdw10 = (as<u32>(m_queue_depth - 1u) << 16) | 1u; // QSIZE | QID=1
    create_sq.cdw11 = (u32{1u} << 16) | 1u;                   // CQID=1 | PC=1
    err = submit_cmd_locked(true, &create_sq);
    if (err.is_err()) {
        m_dma.reset();
        m_bar0 = nullptr;
        m_initialized = false;
        return err;
    }

    m_nsid = 1u;
    m_block_size = lba_bytes;
    m_block_count = nsze;
    return Error::ok();
}

Error NvmeDevice::read_blocks(u64 lba, MutByteRef dst) noexcept {
    if (!m_initialized) return Error{ErrorCode::InvalidArgument, 0};
    if (dst.empty()) return Error::ok();
    if ((dst.size() % m_block_size) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    const u64 blocks = as<u64>(dst.size() / m_block_size);
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    LockGuard<Mutex> lk(m_mu);
    u8* bounce = m_dma.virt() + kBounceOff;
    const u64 bounce_pa = m_dma.phys() + as<u64>(kBounceOff);
    usize off = 0u;
    u64 cur_lba = lba;
    while (off < dst.size()) {
        const usize rem = dst.size() - off;
        const usize chunk = (rem < kBounceBytes) ? rem : kBounceBytes;
        const u32 nlb = as<u32>(chunk / m_block_size);

        NvmeSqe cmd{};
        cmd.cdw0 = 0x02u; // NVM Read
        cmd.nsid = m_nsid;
        encode_prps(bounce_pa, chunk, cmd.prp1, cmd.prp2);
        cmd.cdw10 = as<u32>(cur_lba & 0xFFFFFFFFULL);
        cmd.cdw11 = as<u32>(cur_lba >> 32);
        cmd.cdw12 = nlb - 1u;

        const Error e = submit_cmd_locked(false, &cmd);
        if (e.is_err()) return e;
        mem_copy(dst.data() + off, bounce, chunk);
        off += chunk;
        cur_lba += as<u64>(nlb);
    }
    return Error::ok();
}

Error NvmeDevice::write_blocks(u64 lba, ByteRef src) noexcept {
    if (!m_initialized) return Error{ErrorCode::InvalidArgument, 0};
    if (src.empty()) return Error::ok();
    if ((src.size() % m_block_size) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    const u64 blocks = as<u64>(src.size() / m_block_size);
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    LockGuard<Mutex> lk(m_mu);
    u8* bounce = m_dma.virt() + kBounceOff;
    const u64 bounce_pa = m_dma.phys() + as<u64>(kBounceOff);
    usize off = 0u;
    u64 cur_lba = lba;
    while (off < src.size()) {
        const usize rem = src.size() - off;
        const usize chunk = (rem < kBounceBytes) ? rem : kBounceBytes;
        const u32 nlb = as<u32>(chunk / m_block_size);
        mem_copy(bounce, src.data() + off, chunk);

        NvmeSqe cmd{};
        cmd.cdw0 = 0x01u; // NVM Write
        cmd.nsid = m_nsid;
        encode_prps(bounce_pa, chunk, cmd.prp1, cmd.prp2);
        cmd.cdw10 = as<u32>(cur_lba & 0xFFFFFFFFULL);
        cmd.cdw11 = as<u32>(cur_lba >> 32);
        cmd.cdw12 = nlb - 1u;

        const Error e = submit_cmd_locked(false, &cmd);
        if (e.is_err()) return e;
        off += chunk;
        cur_lba += as<u64>(nlb);
    }
    return Error::ok();
}

Error NvmeDevice::flush() noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (!m_initialized) return Error{ErrorCode::InvalidArgument, 0};
    NvmeSqe cmd{};
    cmd.cdw0 = 0x00u; // NVM Flush
    cmd.nsid = m_nsid;
    return submit_cmd_locked(false, &cmd);
}

#else // !KEEL_FREESTANDING

NvmeDevice::~NvmeDevice() noexcept = default;
void NvmeDevice::shutdown() noexcept { m_block_count = 0u; }
Error NvmeDevice::read_blocks(u64, MutByteRef) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error NvmeDevice::write_blocks(u64, ByteRef) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error NvmeDevice::flush() noexcept { return Error{ErrorCode::NotSupported, 0}; }

#endif // KEEL_FREESTANDING

} // namespace keel::bare
