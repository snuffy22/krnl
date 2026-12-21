// Block device server exposing raw disks and MBR/GPT/APM partitions under /dev/blk*
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "common/stop.h"
#include "common/pci_client.h"
#include "abi/endian.h"
#include "blk-srv/partitions.h"
#include "common/klog.h"
#include "common/lru_cache.h"
#include "common/mem.h"
#include "common/ring_client.h"
#include "drivers/blk_drv.h"
#include "usr/usr.h"

namespace {

inline void mb() { blk::blk_mb(); }

constexpr size_t kMaxShmPages = 16; // pinned pages per client SHM: one 64 KiB scatter/gather request

struct ShmPins {
    uint64_t pa[kMaxShmPages];
    uint32_t npages;
};

usr::ShmVaMap g_shm;
usr::IdMap<ShmPins> g_shm_pins;

inline void fast_copy(void* dst, const void* src, size_t n) {
    auto* d = reinterpret_cast<uint8_t*>(dst);
    const auto* s = reinterpret_cast<const uint8_t*>(src);
    if (((reinterpret_cast<uintptr_t>(d) | reinterpret_cast<uintptr_t>(s)) & 7u) == 0) {
        auto* d64 = reinterpret_cast<uint64_t*>(d);
        const auto* s64 = reinterpret_cast<const uint64_t*>(s);
        size_t w = n >> 3;
        while (w >= 4) {
            d64[0] = s64[0];
            d64[1] = s64[1];
            d64[2] = s64[2];
            d64[3] = s64[3];
            d64 += 4;
            s64 += 4;
            w -= 4;
        }
        while (w > 0) {
            *d64++ = *s64++;
            --w;
        }
        d = reinterpret_cast<uint8_t*>(d64);
        s = reinterpret_cast<const uint8_t*>(s64);
        n &= 7u;
    }
    while (n > 0) {
        *d++ = *s++;
        --n;
    }
}

// Next part of `left` bytes for read_sector/write_sector: whole native sectors first, then a partial one
uint32_t copy_chunk(const blk::BlkDev* dev, uint32_t left) {
    const uint32_t ss = dev->sector_size ? dev->sector_size : 512u;
    const uint32_t cap = dev->max_copy_bytes >= ss ? (dev->max_copy_bytes & ~(ss - 1u)) : ss;
    if (left > cap) return cap;
    return left > ss ? (left & ~(ss - 1u)) : left;
}

// The pins end with the mapping.
char* map_client_shm(abi::IoRing& ring, uint32_t shm_id) {
    if (!g_shm.find(shm_id)) g_shm_pins.erase(shm_id);
    return g_shm.map(ring, shm_id, 0);
}

ShmPins* resolve_client_shm_pages(abi::IoRing& ring, uint32_t shm_id, uint32_t need_pages) {
    if (need_pages == 0 || need_pages > kMaxShmPages || !map_client_shm(ring, shm_id)) return nullptr;
    ShmPins* pins = g_shm_pins.insert(ring, shm_id, ShmPins{});
    if (!pins) return nullptr;
    while (pins->npages < need_pages) {
        const uint32_t p = pins->npages;
        uint64_t pa = 0;
        abi::Sqe sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, shm_id, 0, 4096u, 1u, 201);
        sqe.offset = static_cast<uint64_t>(p) * 4096u;
        sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
        if (usr::ring_call(ring, sqe) != 0 || pa == 0) return nullptr;
        pins->pa[p] = pa;
        pins->npages = p + 1u;
    }
    return pins;
}

// Open sector ranges per disk: exclusive holders (mounted filesystems, mkfs) exclude each other on overlapping
// disks and partitions, like Linux O_EXCL claims; plain opens (readers, dd) never conflict.
class OpenTable {
public:
    // fid (> 0) on success, kErrBusy on conflict
    int32_t claim(uint32_t disk, uint64_t lo, uint64_t hi, bool excl) {
        for (const Open& o : v_) if (excl && o.excl && o.disk == disk && o.lo < hi && lo < o.hi) return abi::kErrBusy;
        do next_ = (next_ + 1) & 0x7fffffffu; while (!next_ || find(next_) < v_.size());
        return v_.push(Open{next_, disk, lo, hi, excl}) ? static_cast<int32_t>(next_) : static_cast<int32_t>(abi::kErrNoMem);
    }

    bool in_use(uint32_t disk) const {
        for (const Open& o : v_) if (o.disk == disk) return true;
        return false;
    }

    void release(uint32_t fid) {
        const size_t i = find(fid);
        if (i < v_.size()) drop(i);
    }

    void forget_disk(uint32_t disk) {
        for (size_t i = v_.size(); i-- > 0;) if (v_[i].disk == disk) drop(i);
    }

private:
    struct Open {
        uint32_t fid;
        uint32_t disk;
        uint64_t lo, hi; // sectors [lo, hi)
        bool excl;
    };

    size_t find(uint32_t fid) const {
        size_t i = 0;
        while (i < v_.size() && v_[i].fid != fid) ++i;
        return i;
    }
    void drop(size_t i) {
        v_[i] = v_.back();
        v_.pop();
    }

    usr::Vec<Open> v_;
    uint32_t next_ = 0;
};

// --- Disks ---

constexpr uint32_t kPageBytes = 4096;
constexpr uint32_t kRequestBytes = 65536;             // largest read or write
constexpr uint32_t kKeyShift = 48;                    // a cache key is the number of the disk, then that of the page

struct Disk {
    uint32_t     number = 0;
    blk::BlkDev* dev = nullptr; // null: RAM disk
    uint8_t*     ram = nullptr;
    int32_t      ep = -1, ep_parts = -1, ep_cdda = -1;
    const char*  scheme = "none";
    mutable bool written = false; // since the drive has last written its cache
    mutable uint64_t ra_next_page = ~0ULL; // adaptive sequential read-ahead tracker
    mutable uint32_t ra_window = 1u;
    usr::Vec<blk::Partition> parts{};
    const char* name() const { return dev ? dev->name : "ramdisk"; }
    uint32_t sector_size() const {
        const uint32_t ss = dev ? dev->sector_size : 512u;
        return (ss == 512u || ss == 2048u || ss == 4096u) ? ss : 512u;
    }
    uint32_t page_sectors() const { return kPageBytes / sector_size(); }
};

abi::IoRing g_ring;
usr::Vec<Disk*> g_disks; // sorted by number
constexpr uint32_t kUnnumbered = ~0u;
struct Slot {
    uint32_t number;
    blk::BlkDev* dev;
    bool detached = false;
};
usr::Vec<Slot> g_slots; // persistent controllers, including empty sockets
OpenTable g_opens;
usr::BlockLruCache g_cache; // of all disks
uint32_t g_dma_multi = 0;
uint32_t g_ra_pages = 0;
uint8_t* g_ra_buf = nullptr;
constexpr uint32_t kMaxRaPages = 16u; // up to 64 KiB per sequential read-ahead burst

blk::DmaMem g_dma; // buffer for drivers that only do DMA
uint32_t g_pid = 0;
constexpr size_t kMaxControllers = 2; // others stay free for isolated drivers

constexpr uint32_t kRamdiskFirst = 64, kRamdiskSectors = 448; // 224 KiB, the rest reads as zeros

Disk* find_disk(uint32_t number) {
    for (Disk* d : g_disks) if (d->number == number) return d;
    return nullptr;
}

int32_t serve(const char* path, uint32_t flags) {
    return usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(path), usr::cstr_len(path), flags, 102));
}

void unserve(int32_t ep) {
    if (ep >= 0) usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kUnserve, static_cast<uint32_t>(ep), 0, 0, 0, 102));
}

// "/dev/blk<number>" followed by `suffix` and `n` unless that is 0
struct Path {
    char text[48]{};
    explicit Path(uint32_t number, const char* suffix = "", uint32_t n = 0) {
        size_t at = usr::append_uint(text, usr::append_str(text, 0, "/dev/blk"), number);
        at = usr::append_str(text, at, suffix);
        if (n) at = usr::append_uint(text, at, n);
        text[at] = '\0';
    }
};

// The buffer grows with the disks; no transfer is going on.
void setup_dma(const blk::BlkDev* dev) {
    if (!dev || !dev->io_direct_batch) return;
    const uint32_t want = dev->max_dma_bytes >= kRequestBytes ? kRequestBytes : kPageBytes;
    for (uint32_t bytes = want; bytes > g_dma.bytes; bytes = bytes > kPageBytes ? kPageBytes : 0u) {
        blk::DmaMem mem;
        if (!mem.alloc(g_ring, bytes, blk::kDma32)) continue;
        g_dma.free(g_ring);
        g_dma = mem;
    }
}

// --- Transfers with a disk ---

bool ram_io(const Disk& d, bool write, uint64_t sec, uint8_t* buf, uint32_t bytes) {
    if (!d.ram) return false;
    const bool inside = sec >= kRamdiskFirst && sec - kRamdiskFirst <= kRamdiskSectors &&
                        (bytes + 511u) / 512u <= kRamdiskSectors - (sec - kRamdiskFirst);
    uint8_t* at = inside ? d.ram + static_cast<size_t>(sec - kRamdiskFirst) * 512u : nullptr;
    if (write && at) __builtin_memcpy(at, buf, bytes);
    else if (!write && at) __builtin_memcpy(buf, at, bytes);
    else if (!write) __builtin_memset(buf, 0, bytes);
    return true;
}

bool dma_io(blk::BlkDev* dev, bool write, uint64_t sec, uint8_t* buf, uint32_t bytes) {
    const uint32_t ss = dev->sector_size ? dev->sector_size : 512u;
    auto* dma = reinterpret_cast<uint8_t*>(g_dma.va);
    uint32_t most = g_dma.bytes & ~(ss - 1u);
    if (dev->max_dma_bytes >= ss && dev->max_dma_bytes < most) most = dev->max_dma_bytes & ~(ss - 1u);
    if (!most) return false;
    for (uint32_t off = 0, chunk; off < bytes; off += chunk) {
        chunk = bytes - off < most ? bytes - off : most;
        if (write) fast_copy(dma, buf + off, chunk);
        const blk::DirectReq req{write, sec + off / ss, g_dma.pa, chunk, 0};
        mb();
        const bool ok = dev->io_direct_batch(dev, g_ring, &req, 1);
        mb();
        if (!ok) return false;
        if (!write) fast_copy(buf + off, dma, chunk);
        if (chunk > ss) ++g_dma_multi;
    }
    return true;
}

bool disk_io(const Disk& d, bool write, uint64_t sec, void* data, uint32_t bytes) {
    auto* buf = static_cast<uint8_t*>(data);
    blk::BlkDev* dev = d.dev;
    if (!dev) return ram_io(d, write, sec, buf, bytes);
    if (write && !dev->write_sector) return false;
    const uint32_t ss = d.sector_size();
    d.written |= write;
    if (dev->io_direct_batch && g_dma.bytes && (bytes & (ss - 1u)) == 0) return dma_io(dev, write, sec, buf, bytes);
    mb();
    for (uint32_t off = 0, chunk; off < bytes; off += chunk) {
        chunk = copy_chunk(dev, bytes - off);
        char* at = reinterpret_cast<char*>(buf + off);
        if (!(write ? dev->write_sector(dev, g_ring, sec + off / ss, at, chunk) : dev->read_sector(dev, g_ring, sec + off / ss, at, chunk))) return false;
    }
    mb();
    return true;
}

// Between a disk and the memory of a client; false if the driver cannot do that and nothing was moved.
bool direct_io(const Disk& d, bool write, uint64_t sec, const abi::IpcMsg& msg, uint32_t bytes, bool* ok) {
    blk::BlkDev* dev = d.dev;
    const uint32_t ss = d.sector_size();
    if (!dev || !dev->io_direct_sg || (write && !dev->write_sector) || ((bytes | msg.shm_offset) & (ss - 1u)) || msg.shm_offset + bytes > kMaxShmPages * kPageBytes) return false;
    const ShmPins* pins = resolve_client_shm_pages(g_ring, msg.shm_id, (msg.shm_offset + bytes + kPageBytes - 1u) / kPageBytes);
    if (!pins) return false;
    blk::SgSeg segs[kMaxShmPages]{};
    size_t n = 0;
    for (uint32_t off = msg.shm_offset, left = bytes, take; left; off += take, left -= take) {
        const uint32_t in_page = off % kPageBytes;
        take = kPageBytes - in_page < left ? kPageBytes - in_page : left;
        const uint64_t pa = pins->pa[off / kPageBytes] + in_page;
        if (dev->dma32 && pa + take > blk::kDma32) return false;
        if (n && segs[n - 1u].phys_addr + segs[n - 1u].byte_len == pa) segs[n - 1u].byte_len += take;
        else segs[n++] = blk::SgSeg{pa, take};
    }
    d.written |= write;
    mb();
    *ok = dev->io_direct_sg(dev, g_ring, write, sec, segs, n);
    mb();
    if (!*ok) g_shm.entry(msg.shm_id)->owner = msg.client_id; // the disk may still write there
    else if (bytes > ss) ++g_dma_multi;
    return true;
}

// Uncached native-sector bounce fallback (used for end-of-disk partial pages or unaligned I/O without cache).
bool unaligned_io(const Disk& d, bool write, uint64_t byte_off, uint8_t* data, uint32_t len) {
    const uint32_t ss = d.sector_size();
    uint8_t secbuf[kPageBytes];
    for (uint32_t done = 0, take; done < len; done += take) {
        const uint64_t lba = (byte_off + done) / ss;
        const auto off = static_cast<uint32_t>((byte_off + done) % ss);
        take = ss - off < len - done ? ss - off : len - done;
        if (!write || off != 0 || take < ss) {
            if (!disk_io(d, false, lba, secbuf, ss)) return false;
        }
        if (write) {
            fast_copy(secbuf + off, data + done, take);
            if (!disk_io(d, true, lba, secbuf, ss)) return false;
        } else {
            fast_copy(data + done, secbuf + off, take);
        }
    }
    return true;
}

// --- Cache ---

uint64_t page_key(const Disk& d, uint64_t page) { return static_cast<uint64_t>(d.number) << kKeyShift | page; }

bool write_page(uint64_t key, uint8_t* data) {
    const Disk* d = find_disk(static_cast<uint32_t>(key >> kKeyShift));
    return d && disk_io(*d, true, (key & ((uint64_t{1} << kKeyShift) - 1u)) * d->page_sectors(), data, kPageBytes);
}

// False when the disk refuses a page, which then stays in the cache.
bool flush_disk(const Disk& d) {
    return g_cache.flush_if([&](uint64_t key) { return key >> kKeyShift == d.number; }, write_page);
}

// The same, and the drive writes its own cache: the disk may lose its power then. For sync, fsync() and before a disk goes.
bool sync_disk(const Disk& d) {
    if (!flush_disk(d)) return false;
    if (d.written && d.dev && d.dev->sync && !d.dev->sync(d.dev, g_ring)) return false;
    d.written = false;
    return true;
}

bool sync_disks() {
    bool ok = true;
    for (const Disk* d : g_disks) ok &= sync_disk(*d);
    return ok;
}

// Before a transfer past the cache; a write also drops the pages it overlaps.
bool flush_range(const Disk& d, uint64_t byte_off, uint32_t len, bool drop) {
    if (!g_cache.ready() || !len || (!drop && g_cache.stats().dirty_slots == 0)) return true;
    const uint64_t first = byte_off / kPageBytes, last = (byte_off + len - 1u) / kPageBytes;
    for (uint64_t p = first; p <= last; ++p) {
        const uint32_t slot = g_cache.peek(page_key(d, p));
        if (slot != usr::kCacheNil && g_cache.is_dirty(slot) && !g_cache.flush_key(page_key(d, p), write_page)) return false;
    }
    for (uint64_t p = first; drop && p <= last; ++p) (void)g_cache.invalidate(page_key(d, p));
    return true;
}

uint8_t* ensure_ra_buf() {
    if (g_ra_buf) return g_ra_buf;
    uint64_t va = 0;
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kMap, 0, 0, kMaxRaPages * kPageBytes,
                                abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 207);
    sq.aux[0] = reinterpret_cast<uintptr_t>(&va);
    if (usr::ring_call(g_ring, sq) == 0 && va != 0) {
        g_ra_buf = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(va));
    }
    return g_ra_buf;
}

bool try_readahead(const Disk& d, uint64_t page) {
    if (!d.dev || !g_cache.ready() || d.ra_window <= 1u) return false;
    uint32_t max_p = d.ra_window;
    const uint32_t cache_lim = g_cache.slot_count() / 4u;
    if (cache_lim < 2u) return false;
    if (max_p > cache_lim) max_p = cache_lim;
    if (max_p > kMaxRaPages) max_p = kMaxRaPages;
    // Only batch when the driver can actually transfer > 1 page per command
    const uint32_t drv_bytes = (d.dev->io_direct_batch && g_dma.bytes) ? g_dma.bytes : d.dev->max_copy_bytes;
    const uint32_t drv_lim = drv_bytes / kPageBytes;
    if (drv_lim < 2u) return false;
    if (max_p > drv_lim) max_p = drv_lim;

    uint32_t count = 0;
    while (count < max_p && g_cache.peek(page_key(d, page + count)) == usr::kCacheNil) ++count;
    if (count < 2u) return false;

    uint8_t* tmp = ensure_ra_buf();
    if (!tmp || !disk_io(d, false, page * d.page_sectors(), tmp, count * kPageBytes)) return false;

    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t k = page_key(d, page + i);
        const uint32_t s = g_cache.insert_or_acquire(k, write_page);
        if (s != usr::kCacheNil) fast_copy(g_cache.slot_data(s), tmp + i * kPageBytes, kPageBytes);
    }
    d.ra_next_page = page + count;
    g_ra_pages += count - 1u;
    return g_cache.peek(page_key(d, page)) != usr::kCacheNil;
}

bool cached_io(const Disk& d, bool write, uint64_t byte_off, uint8_t* buf, uint32_t len) {
    if (write) d.ra_window = 1u;
    for (uint32_t done = 0, take; done < len; done += take) {
        const uint64_t at = byte_off + done, page = at / kPageBytes, key = page_key(d, page);
        const auto in_page = static_cast<uint32_t>(at % kPageBytes);
        take = kPageBytes - in_page < len - done ? kPageBytes - in_page : len - done;
        uint8_t* data = buf + done;
        uint32_t slot = g_cache.lookup(key);
        if (slot == usr::kCacheNil) {
            if (!write) {
                if (page == d.ra_next_page) {
                    if (d.ra_window < kMaxRaPages) d.ra_window *= 2u;
                    if (try_readahead(d, page)) slot = g_cache.lookup(key);
                } else {
                    d.ra_window = 1u;
                    d.ra_next_page = page + 1u;
                }
            }
            if (slot == usr::kCacheNil) {
                slot = g_cache.insert_or_acquire(key, write_page);
                const bool fill = !write || take < kPageBytes;
                if (slot == usr::kCacheNil || (fill && !disk_io(d, false, page * d.page_sectors(), g_cache.slot_data(slot), kPageBytes))) {
                    (void)g_cache.invalidate(key);
                    d.ra_window = 1u;
                    if (!unaligned_io(d, write, at, data, take)) return false;
                    continue;
                }
                if (!write) d.ra_next_page = page + 1u;
            }
        }
        uint8_t* cached = g_cache.slot_data(slot) + in_page;
        fast_copy(write ? cached : data, write ? data : cached, take);
        if (write) g_cache.mark_dirty(slot);
    }
    const uint32_t limit = g_cache.slot_count() * 3u / 4u;
    if (write && limit && g_cache.stats().dirty_slots >= limit)
        for (const Disk* each : g_disks) (void)flush_disk(*each); // what fails stays, and the next sync reports it
    return true;
}

// --- Disks that come and go ---

void add_disk(blk::BlkDev* dev, uint8_t* ram, uint32_t number) {
    auto* d = usr::make<Disk>();
    size_t at = 0;
    while (at < g_disks.size() && g_disks[at]->number < number) ++at;
    if (!d || !g_disks.push(d)) {
        usr::destroy(d);
        if (dev && !dev->media_ready && dev->release) dev->release(dev, g_ring);
        return;
    }
    for (size_t i = g_disks.size() - 1u; i > at; --i) g_disks[i] = g_disks[i - 1u];
    g_disks[at] = d;
    setup_dma(dev);
    d->number = number;
    d->dev = dev;
    d->ram = ram;
    d->ep = serve(Path(number).text, abi::kServeOpenNotify);
    if (dev) {
        d->scheme = blk::read_partitions(dev, g_ring, &d->parts);
        for (blk::Partition& p : d->parts) p.ep = serve(Path(number, "p", p.number).text, abi::kServeOpenNotify);
    }
    d->ep_parts = serve(Path(number, ".parts").text, 0); // last: tells that the partitions are there
    if (dev && dev->read_cdda) d->ep_cdda = serve(Path(number, ".cdda").text, 0);
    usr::KlogLine(g_ring).s("blk").u(number).s(": ").s(d->name()).s(" (").u(d->sector_size()).s("B), ").u(static_cast<uint32_t>(d->parts.size())).s(" partitions (").s(d->scheme).s(")");
}

// Blocks in the cache are lost, clients get errors from here on.
void remove_disk(Disk* d) {
    if (d->ep_cdda >= 0) unserve(d->ep_cdda);
    unserve(d->ep_parts);
    for (const blk::Partition& p : d->parts) unserve(p.ep);
    unserve(d->ep);
    g_opens.forget_disk(d->number);
    const uint32_t lost = g_cache.invalidate_if([&](uint64_t key) { return key >> kKeyShift == d->number; });
    {
        usr::KlogLine log(g_ring);
        log.s("blk").u(d->number).s(": ").s(d->name()).s(" removed");
        if (lost) log.s(", ").u(lost * (kPageBytes / 1024u)).s(" KiB were not written");
    }
    size_t k = 0;
    for (Disk* o : g_disks) if (o != d) g_disks[k++] = o;
    g_disks.pop();
    if (d->dev && !d->dev->media_ready && d->dev->release) d->dev->release(d->dev, g_ring);
    usr::destroy(d);
}

// Keep the slot number reserved when empty, even if another disk arrives.
// Unserve and discard the old disk before the controller can accept new media.
bool reserved(uint32_t number) {
    for (const Slot& slot : g_slots) if (slot.number == number) return true;
    return false;
}

uint32_t next_number() {
    uint32_t number = 0;
    while (find_disk(number) || reserved(number)) ++number;
    return number;
}

void register_device(blk::BlkDev* dev) {
    const uint32_t number = next_number();
    if (dev->media_ready) {
        if (!g_slots.push(Slot{number, dev})) {
            if (dev->release) dev->release(dev, g_ring);
            return;
        }
        if (!dev->media_ready(dev, g_ring, false)) {
            // Do not leave gaps for unused SATA sockets at boot.
            if (dev->pci_bdf != blk::kNoPci) g_slots[g_slots.size() - 1].number = kUnnumbered;
            return;
        }
    }
    add_disk(dev, nullptr, number);
}

void poll_slots() {
    for (Slot& slot : g_slots) {
        if (slot.detached) continue;
        Disk* disk = find_disk(slot.number);
        const bool ready = slot.dev->media_ready(slot.dev, g_ring, disk != nullptr);
        if (disk && !ready) remove_disk(disk);
        if (!disk && ready) {
            if (slot.number == kUnnumbered) slot.number = next_number();
            add_disk(slot.dev, nullptr, slot.number);
        }
    }
}

// Takes up the USB disks that were plugged in or out since the last look; a scan finds every disk that is not in use.
bool update_disks(bool scan) {
    usr::Vec<blk::BlkDev*> devs;
    if (scan) {
        for (const Disk* d : g_disks) if (d->dev && !devs.push(d->dev)) return false;
        for (const Slot& slot : g_slots) if (!find_disk(slot.number) && !devs.push(slot.dev)) return false;
    }
    const size_t known = devs.size();
    if (scan) blk::probe_blk_all(g_ring, &devs, kMaxControllers, g_pid, true);
    else blk::usb_disks_find(&devs);
    for (size_t i = 0; i < g_disks.size();) {
        Disk* d = g_disks[i];
        if (d->dev && d->dev->usb_id && !blk::usb_disk_present(d->dev)) remove_disk(d);
        else ++i;
    }
    for (size_t i = known; i < devs.size(); ++i) register_device(devs[i]);
    if (scan) {
        for (Slot& slot : g_slots) slot.detached = false;
        poll_slots();
    }
    return true;
}

// Hands back a disk that nobody uses: its controller, for example to an isolated driver, or before it is unplugged.
int32_t detach_disk(uint32_t number) {
    Disk* d = find_disk(number);
    if (!d || !d->dev) return abi::kErrNoEnt;
    if (!d->dev->release || (d->dev->pci_bdf == blk::kNoPci && !d->dev->usb_id)) return abi::kErrNotImpl;
    if (g_opens.in_use(number)) return abi::kErrBusy;
    if (!sync_disk(*d)) return abi::kErrIo;
    // A non-removable port can be released directly. Keep its controller
    // bound until the last disk goes away.
    if (d->dev->ahci_port && !d->dev->media_ready) {
        for (const Disk* other : g_disks) {
            if (other == d || !other->dev || other->dev->pci_bdf != d->dev->pci_bdf) continue;
            remove_disk(d);
            return abi::kErrOk;
        }
    }
    const uint32_t bdf = d->dev->pci_bdf;
    if (bdf != blk::kNoPci) {
        for (const Disk* other : g_disks) {
            if (other == d || !other->dev || other->dev->pci_bdf != bdf) continue;
            for (Slot& slot : g_slots) {
                if (slot.dev != d->dev) continue;
                slot.detached = true;
                remove_disk(d);
                return abi::kErrOk;
            }
            return abi::kErrBusy;
        }
    }
    remove_disk(d);
    if (bdf == blk::kNoPci) return abi::kErrOk;
    // Last disk: release every port, including empty and detached sockets.
    for (size_t i = 0; i < g_slots.size();) {
        auto* dev = g_slots[i].dev;
        if (dev->pci_bdf != bdf) { ++i; continue; }
        g_slots[i] = g_slots[g_slots.size() - 1];
        g_slots.pop();
        dev->release(dev, g_ring);
    }
    char row[8];
    usr::pci_format_bdf(row, bdf);
    return usr::pci_unbind(g_ring, row) >= 0 ? abi::kErrOk : abi::kErrBusy;
}

// --- Requests ---

// Client memory of a request, null unless all of it is there
char* client_data(const abi::IpcMsg& msg) {
    char* base = msg.shm_id ? map_client_shm(g_ring, msg.shm_id) : nullptr;
    const uint64_t size = base ? g_shm.entry(msg.shm_id)->size : 0u;
    return msg.shm_offset <= size && msg.len <= size - msg.shm_offset ? base + msg.shm_offset : nullptr;
}

class Text {
public:
    Text& s(const char* t) {
        (void)v_.append(t, usr::cstr_len(t));
        return *this;
    }
    Text& u(uint64_t n) {
        char b[24];
        (void)v_.append(b, usr::append_uint(b, 0, n));
        return *this;
    }
    int32_t read(const abi::IpcMsg& msg) const {
        char* dst = msg.len ? client_data(msg) : nullptr;
        return dst ? static_cast<int32_t>(usr::read_slice(v_.data(), v_.size(), msg.file_offset, dst, msg.len)) : static_cast<int32_t>(abi::kErrInval);
    }

private:
    usr::Vec<char> v_;
};

char g_optical_reply[512]{};
uint64_t g_trims = 0;
uint64_t g_trim_sectors = 0;

int32_t discard_ranges(const Disk& d, uint64_t first, uint64_t count, const abi::BlkDiscardRange* ranges, size_t n) {
    if (!d.dev || !d.dev->discard) return abi::kErrNotImpl;
    const uint32_t ss = d.sector_size();
    for (size_t i = 0; i < n; ++i) {
        const uint64_t off = ranges[i].offset;
        const uint64_t len = ranges[i].length;
        if (len < ss || off > ~uint64_t{0} - len) continue;
        const uint64_t start_sec = (off + ss - 1u) / ss;
        const uint64_t end_sec   = (off + len) / ss;
        if (end_sec <= start_sec || start_sec >= count) continue;
        const uint64_t clamped_end = end_sec < count ? end_sec : count;
        const uint64_t lba = first + start_sec;
        const uint64_t nsecs = clamped_end - start_sec;
        // Flush any dirty boundary pages and drop cached pages overlapping the discarded range.
        if (g_cache.ready()) {
            const uint64_t b0 = lba * ss;
            const uint64_t b1 = (lba + nsecs) * ss - 1u;
            const uint64_t p0 = b0 / kPageBytes;
            const uint64_t p1 = b1 / kPageBytes;
            for (uint64_t p = p0; p <= p1; ++p) {
                const uint64_t k = page_key(d, p);
                const uint32_t slot = g_cache.peek(k);
                if (slot != usr::kCacheNil) {
                    const bool partial = (p == p0 && (b0 % kPageBytes) != 0) ||
                                         (p == p1 && ((b1 + 1u) % kPageBytes) != 0);
                    if (partial && g_cache.is_dirty(slot) && !g_cache.flush_key(k, write_page)) return abi::kErrIo;
                    (void)g_cache.invalidate(k);
                }
            }
        }
        if (!d.dev->discard(d.dev, g_ring, lba, nsecs)) return abi::kErrIo;
        ++g_trims;
        g_trim_sectors += nsecs;
    }
    return abi::kErrOk;
}

int32_t read_ctl(const abi::IpcMsg& msg) {
    const usr::CacheStats& c = g_cache.stats();
    const Disk* first = find_disk(0);
    Text t;
    t.s("drv=").s(first ? first->name() : "none").s(" hits=").u(c.hits).s(" misses=").u(c.misses).s(" dirty=").u(c.dirty_slots);
    t.s(" dirty_flushes=").u(c.dirty_writes).s(" evictions=").u(c.evictions).s(" dma_multi=").u(g_dma_multi).s(" ra_pages=").u(g_ra_pages);
    t.s(" slots=").u(c.slots).s(" bytes=").u(c.capacity_bytes).s(" bs=").u(first ? first->sector_size() : 512u);
    if (first && first->dev && first->dev->sectors) t.s(" sectors=").u(first->dev->sectors);
    if (first && first->dev && !first->dev->write_sector) t.s(" ro=1");
    if (first && first->dev && first->dev->discard) t.s(" trim=1");
    if (g_trims) t.s(" trims=").u(g_trims).s(" trim_sectors=").u(g_trim_sectors);
    for (const Disk* d : g_disks) if (d->number) t.s(" blk").u(d->number).s("=").s(d->name());
    if (g_optical_reply[0]) t.s(" optical=[").s(g_optical_reply).s("]");
    return t.s("\n").read(msg);
}

// "detach blk<n>", "scan", "optical <n> <cmd>", or sync all disks.
int32_t write_ctl(const abi::IpcMsg& msg) {
    static constexpr char kDetach[] = "detach blk", kScan[] = "scan", kOptical[] = "optical ";
    constexpr size_t kPrefix = sizeof(kDetach) - 1u;
    const auto len = static_cast<int32_t>(msg.len);
    const char* text = msg.shm_id ? client_data(msg) : msg.len <= sizeof(msg.data) ? msg.data : nullptr;
    if (text && msg.len > kPrefix && __builtin_memcmp(text, kDetach, kPrefix) == 0) {
        uint32_t number = 0;
        size_t i = kPrefix;
        for (; i < msg.len && text[i] >= '0' && text[i] <= '9' && number < 100000u; ++i) number = number * 10u + static_cast<uint32_t>(text[i] - '0');
        if (i == kPrefix || (i < msg.len && text[i] != '\n' && text[i] != '\0')) return abi::kErrInval;
        const int32_t r = detach_disk(number);
        return r == abi::kErrOk ? len : r;
    }
    if (text && msg.len > sizeof(kOptical) - 1u && __builtin_memcmp(text, kOptical, sizeof(kOptical) - 1u) == 0) {
        size_t i = sizeof(kOptical) - 1u;
        uint32_t number = 0;
        const size_t start = i;
        for (; i < msg.len && text[i] >= '0' && text[i] <= '9' && number < 100000u; ++i) number = number * 10u + static_cast<uint32_t>(text[i] - '0');
        if (i == start || i >= msg.len || text[i] != ' ') return abi::kErrInval;
        ++i;
        size_t clen = msg.len - i;
        while (clen > 0 && (text[i + clen - 1u] == '\n' || text[i + clen - 1u] == '\r' || text[i + clen - 1u] == '\0')) --clen;
        const Disk* d = find_disk(number);
        if (!d || !d->dev || !d->dev->optical_cmd) return abi::kErrNoEnt;
        (void)flush_disk(*d);
        g_optical_reply[0] = '\0';
        size_t rlen = 0;
        const bool ok = d->dev->optical_cmd(d->dev, g_ring, text + i, clen, g_optical_reply, sizeof(g_optical_reply), &rlen);
        return ok ? len : static_cast<int32_t>(abi::kErrIo);
    }
    if (text && msg.len > 5u && __builtin_memcmp(text, "trim ", 5u) == 0) {
        size_t i = 5u;
        auto parse_u64 = [&](uint64_t& out) -> bool {
            while (i < msg.len && text[i] == ' ') ++i;
            const size_t s = i;
            uint64_t v = 0;
            for (; i < msg.len && text[i] >= '0' && text[i] <= '9'; ++i) v = v * 10u + static_cast<uint64_t>(text[i] - '0');
            if (i == s) return false;
            out = v;
            return true;
        };
        uint64_t num = 0, lba = 0, secs = 0;
        if (!parse_u64(num) || !parse_u64(lba) || !parse_u64(secs) || !secs) return abi::kErrInval;
        const Disk* d = find_disk(static_cast<uint32_t>(num));
        if (!d || !d->dev) return abi::kErrNoEnt;
        const uint64_t cap = d->dev->sectors ? d->dev->sectors : ~uint64_t{0} / d->sector_size();
        const abi::BlkDiscardRange r{lba * d->sector_size(), secs * d->sector_size()};
        const int32_t rc = discard_ranges(*d, 0, cap, &r, 1u);
        return rc == abi::kErrOk ? len : rc;
    }
    if (text && msg.len >= sizeof(kScan) - 1u && __builtin_memcmp(text, kScan, sizeof(kScan) - 1u) == 0)
        return update_disks(true) ? len : static_cast<int32_t>(abi::kErrNoMem);
    return sync_disks() ? len : static_cast<int32_t>(abi::kErrIo);
}

int32_t read_parts(const Disk& d, const abi::IpcMsg& msg) {
    Text t;
    t.s("scheme=").s(d.scheme).s("\n");
    for (const blk::Partition& p : d.parts) {
        t.s(Path(d.number, "p", p.number).text).s(" lba=").u(p.start).s(" sectors=").u(p.count).s(" type=").s(p.label[0] ? p.label : "part");
        if (p.uuid[0]) t.s(" partuuid=").s(p.uuid);
        t.s("\n");
    }
    return t.read(msg);
}

int32_t read_write(const Disk& d, uint64_t first, uint64_t count, const abi::IpcMsg& msg) {
    const bool write = msg.op == static_cast<uint32_t>(abi::OpCode::kWrite);
    if (write && d.dev && !d.dev->write_sector) return abi::kErrPerm;
    if (write && msg.file_offset == abi::kBlkDiscard) {
        const char* payload = msg.shm_id ? client_data(msg) : (msg.len <= sizeof(msg.data) ? msg.data : nullptr);
        if (!payload || !msg.len || (msg.len % sizeof(abi::BlkDiscardRange)) != 0u) return abi::kErrInval;
        return discard_ranges(d, first, count, reinterpret_cast<const abi::BlkDiscardRange*>(payload),
                              msg.len / sizeof(abi::BlkDiscardRange));
    }
    if (!write && !msg.len) return (msg.file_offset == abi::kBlkSyncDrive ? sync_disk(d) : flush_disk(d)) ? 0 : static_cast<int32_t>(abi::kErrIo);
    if (!msg.len || msg.len > kRequestBytes) return abi::kErrInval;
    const uint32_t ss = d.sector_size();
    const uint32_t ss_mask = ss - 1u;
    const uint64_t at = msg.file_offset / ss;
    const auto skip = static_cast<uint32_t>(msg.file_offset & ss_mask);
    if (at >= count) return 0; // the end of the partition or disk
    const uint64_t left = count - at > kRequestBytes / ss ? kRequestBytes : (count - at) * ss - skip;
    const uint32_t len = msg.len < left ? msg.len : static_cast<uint32_t>(left);
    const uint64_t base_byte = first * ss;
    if (base_byte / ss != first || msg.file_offset > ~uint64_t{0} - base_byte) return abi::kErrInval;
    const uint64_t byte_off = base_byte + msg.file_offset;
    if (byte_off / kPageBytes >= (uint64_t{1} << kKeyShift)) return abi::kErrInval;
    char* mem = client_data(msg);
    if (!mem) return abi::kErrInval;
    auto* data = reinterpret_cast<uint8_t*>(mem);

    if (len <= kPageBytes && g_cache.ready())
        return cached_io(d, write, byte_off, data, len) ? static_cast<int32_t>(len) : static_cast<int32_t>(abi::kErrIo);
    if ((byte_off | len) & ss_mask) {
        if (g_cache.ready())
            return cached_io(d, write, byte_off, data, len) ? static_cast<int32_t>(len) : static_cast<int32_t>(abi::kErrIo);
        if (write) return abi::kErrInval;
        return unaligned_io(d, false, byte_off, data, len) ? static_cast<int32_t>(len) : static_cast<int32_t>(abi::kErrIo);
    }
    if (!flush_range(d, byte_off, len, write)) return abi::kErrIo;
    const uint64_t sec = byte_off / ss;
    bool ok = true;
    if (!direct_io(d, write, sec, msg, len, &ok)) {
        ok = disk_io(d, write, sec, data, len);
    }
    return ok ? static_cast<int32_t>(len) : static_cast<int32_t>(abi::kErrIo);
}

int32_t handle(const abi::IpcMsg& msg, int32_t ep_ctl) {
    const auto ep = static_cast<int32_t>(msg.reserved);
    const auto op = static_cast<abi::OpCode>(msg.op);
    const bool read = op == abi::OpCode::kRead, write = op == abi::OpCode::kWrite, close = op == abi::OpCode::kClose;
    if (ep == ep_ctl) return read ? read_ctl(msg) : write ? write_ctl(msg) : close ? abi::kErrOk : abi::kErrInval;
    for (const Disk* d : g_disks) {
        if (ep == d->ep_parts) return read ? read_parts(*d, msg) : close ? abi::kErrOk : abi::kErrInval;
        if (ep == d->ep_cdda && d->dev && d->dev->read_cdda) {
            if (close) return abi::kErrOk;
            if (!read || !msg.len || msg.len > kRequestBytes) return abi::kErrInval;
            constexpr uint32_t kCddaBytes = 2352u;
            if ((msg.file_offset % kCddaBytes) != 0u || (msg.len % kCddaBytes) != 0u) return abi::kErrInval;
            char* dst = client_data(msg);
            if (!dst) return abi::kErrInval;
            const uint32_t lba = static_cast<uint32_t>(msg.file_offset / kCddaBytes);
            const uint32_t secs = static_cast<uint32_t>(msg.len / kCddaBytes);
            return d->dev->read_cdda(d->dev, g_ring, lba, dst, secs) ? static_cast<int32_t>(msg.len)
                                                                     : static_cast<int32_t>(abi::kErrIo);
        }
        const uint64_t capacity = d->dev && d->dev->sectors ? d->dev->sectors : ~uint64_t{0} / d->sector_size();
        uint64_t first = 0, count = capacity;
        bool found = ep == d->ep;
        for (size_t i = 0; i < d->parts.size() && !found; ++i) {
            if (ep != d->parts[i].ep) continue;
            found = true;
            first = d->parts[i].start;
            count = d->parts[i].count;
        }
        if (!found) continue;
        if (!close && d->dev && d->dev->media_changed && d->dev->media_changed(d->dev)) return abi::kErrIo;
        if (first >= capacity || count > capacity - first) return abi::kErrInval;
        if (op == abi::OpCode::kOpen && d->dev && !d->dev->write_sector && (msg.file_offset & abi::kOpenWrite)) return abi::kErrPerm;
        if (op == abi::OpCode::kOpen) return g_opens.claim(d->number, first, first + count, (msg.file_offset & abi::kOpenExclusive) != 0);
        if (close) {
            g_opens.release(msg.fid);
            if (!g_opens.in_use(d->number)) (void)sync_disk(*d); // it may be unplugged now
            return abi::kErrOk;
        }
        return read || write ? read_write(*d, first, count, msg) : static_cast<int32_t>(abi::kErrInval);
    }
    return abi::kErrInval;
}

[[noreturn]] void run(int32_t ep_ctl) {
    (void)usr::take_stop_requests(g_ring);
    // Where the disks at boot did not need the USB service it may still come.
    constexpr uint32_t kAttachMs = 500, kAttachTries = 40, kPollMs = 100;
    uint32_t tries = blk::usb_disks_event() ? 0u : kAttachTries * (g_slots.empty() ? 1u : kAttachMs / kPollMs);
    uint64_t next_poll = 0;
    abi::IpcMsg msg;
    bool has_reply = false;
    uint32_t reply_id = 0, status = 0;
    for (;;) {
        if (usr::stop_requested()) {
            const bool ok = sync_disks();
            for (Disk* d : g_disks)
                if (d->dev && !d->dev->media_ready && d->dev->release) d->dev->release(d->dev, g_ring);
            for (const Slot& slot : g_slots)
                if (slot.dev->release) slot.dev->release(slot.dev, g_ring);
            usr::exit(g_ring, ok ? 0 : 1);
        }
        abi::Sqe recv = usr::make_sqe(abi::OpCode::kIpcRecv, abi::kIpcRecvAny, reinterpret_cast<uintptr_t>(&msg), sizeof(msg), 0, 241);
        if (!g_slots.empty()) {
            // Check the deadline under continuous traffic as well as on an
            // idle timeout. Complete the previous IPC before ending its service.
            const uint64_t now = usr::clock_us(g_ring);
            if (now >= next_poll) {
                if (has_reply) usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kIpcReply, reply_id, 0, 0, status, 240));
                has_reply = false;
                poll_slots();
                next_poll = now + kPollMs * 1000u;
            }
            recv.op_flags |= abi::kIpcRecvTimeout;
            recv.aux[1] = (next_poll - now + 999u) / 1000u;
        }
        if (tries && blk::usb_disks_attach(g_ring, 0)) tries = 0;
        if (const uint32_t* event = blk::usb_disks_event()) {
            recv.op_flags |= abi::kIpcRecvWakeFutex;
            recv.offset = blk::usb_disks_arm();
            recv.aux[2] = reinterpret_cast<uintptr_t>(event);
            if (blk::usb_disks_changed()) {
                if (has_reply) usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kIpcReply, reply_id, 0, 0, status, 240));
                has_reply = false;
                (void)update_disks(false);
                continue;
            }
        } else if (tries && g_slots.empty()) {
            recv.op_flags |= abi::kIpcRecvTimeout;
            recv.aux[1] = kAttachMs;
        }
        if (!(recv.op_flags & abi::kIpcRecvWakeFutex)) usr::stop_ends_wait(recv);
        const int32_t r = usr::ipc_reply_and_recv(g_ring, recv, has_reply, reply_id, status);
        has_reply = r > 0;
        if (has_reply) {
            status = static_cast<uint32_t>(handle(msg, ep_ctl));
            reply_id = msg.req_id;
        } else if (tries && r == abi::kErrAgain) {
            --tries;
        }
    }
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t task_id) {
    usr::ring_init(g_ring);
    usr::init_heap(&g_ring);

    usr::Vec<blk::BlkDev*> devs;
    g_pid = static_cast<uint32_t>(task_id);
    const bool fallback = !blk::probe_blk_all(g_ring, &devs, kMaxControllers, g_pid);
    uint8_t* ram = nullptr;
    if (fallback) {
        uint64_t va = 0;
        abi::Sqe map = usr::make_sqe(abi::OpCode::kMap, 0, 0, kRamdiskSectors * 512u, abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 107);
        map.aux[0] = reinterpret_cast<uintptr_t>(&va);
        if (usr::ring_call(g_ring, map) == 0) ram = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(va));
    }

    for (const blk::BlkDev* dev : devs) setup_dma(dev); // contiguous memory before the cache takes its share

    // About 2 % of the memory
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__) && !defined(__mips__)
    constexpr size_t kCacheMin = 256u * 1024u, kCacheMax = 16u * 1024u * 1024u;
#elif defined(__mips__) || defined(__sparc__) || (defined(__powerpc__) && !defined(__powerpc64__))
    constexpr size_t kCacheMin = 128u * 1024u, kCacheMax = 1024u * 1024u; // 4 MiB user window: leaves room for the memory of clients
#else
    constexpr size_t kCacheMin = 128u * 1024u, kCacheMax = 4u * 1024u * 1024u;
#endif
    (void)g_cache.init_scaled(g_ring, kPageBytes, 5u, kCacheMin, kCacheMax, 8u);

    if (fallback) add_disk(nullptr, ram, 0);
    for (blk::BlkDev* dev : devs) register_device(dev);

    static constexpr char kAlias[] = "/disk0", kFirst[] = "/dev/blk0";
    abi::Sqe bind = usr::make_sqe(abi::OpCode::kBind, 0, reinterpret_cast<uintptr_t>(kAlias), sizeof(kAlias) - 1u, 0, 103);
    bind.aux[0] = reinterpret_cast<uintptr_t>(kFirst);
    bind.aux[1] = sizeof(kFirst) - 1u;
    usr::ring_call(g_ring, bind);

    run(serve("/dev/blk0.ctl", 0));
}
