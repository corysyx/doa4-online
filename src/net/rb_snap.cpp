// DOA4 rollback, milestone 2: the save / restore test (rb_snap.h says what it does).
#include "rb_snap.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifndef DOA4_RB_HOST_TEST
#include <atomic>
#include <chrono>

#include <fmt/format.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xevent.h>
#include <rex/system/xobject.h>
#include <rex/system/xmemory.h>
#include <rex/system/xthread.h>

#include <map>
#include <mutex>

#include "np_det.h"
#include "np_session.h"
#include "rb_xma.h"

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace doa4::rb {

namespace {

bool ParseU32(std::string_view t, uint32_t* out) {
  if (t.empty() || t.size() > 9) return false;
  uint32_t v = 0;
  for (char c : t) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + uint32_t(c - '0');
  }
  *out = v;
  return true;
}

std::string_view Trim(std::string_view t) {
  while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.remove_prefix(1);
  while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.remove_suffix(1);
  return t;
}

}  // namespace

SnapConfig ParseSnapConfig(std::string_view text, std::string* error) {
  SnapConfig c;
  text = Trim(text);
  if (text.empty() || text == "0" || text == "off") return c;
  if (text == "1" || text == "on") {
    c.on = true;
    return c;
  }
  uint32_t v[4] = {c.at, c.frames, c.every, c.count};
  size_t n = 0;
  while (true) {
    const size_t comma = text.find(',');
    const std::string_view part = Trim(text.substr(0, comma));
    if (n == 4 || !ParseU32(part, &v[n])) {
      if (error) *error = "DOA4_NP_SNAPTEST: expected at,frames[,every[,count]] (whole numbers), got '" + std::string(text) + "'";
      return SnapConfig{};
    }
    ++n;
    if (comma == std::string_view::npos) break;
    text.remove_prefix(comma + 1);
  }
  if (n < 2 || v[1] < 1 || v[1] > 120 || v[3] < 1 || v[3] > 1000) {
    if (error) *error = "DOA4_NP_SNAPTEST: needs at,frames with frames 1-120 (and count 1-1000)";
    return SnapConfig{};
  }
  c.on = true;
  c.at = v[0];
  c.frames = v[1];
  c.every = v[2];
  c.count = v[3];
  return c;
}

bool SnapPage(uint32_t page, uint32_t skip_lo, uint32_t skip_hi) {
  if (page >= skip_lo && page < skip_hi) return false;
  switch (AreaOf(page)) {
    case Area::kHeap4K:
    case Area::kHeap64K:
    case Area::kXexData:
    case Area::kXexOther:
    case Area::kHeap90:
      return page != 0;  // (page 0 is never game memory)
    default:
      return false;  // thread stacks, physical memory
  }
}

std::vector<Range> Runs(const unsigned char* map, size_t pages) {
  std::vector<Range> out;
  size_t i = 0;
  while (i < pages) {
    if (!map[i]) {
      ++i;
      continue;
    }
    size_t j = i;
    while (j < pages && map[j]) ++j;
    out.push_back(Range{uint32_t(i), uint32_t(j - i)});
    i = j;
  }
  return out;
}

std::string EqualText(const std::vector<bool>& equal) {
  std::string text = std::to_string(equal.size()) + " boundaries:";
  size_t i = 0;
  while (i < equal.size()) {
    size_t j = i;
    while (j < equal.size() && equal[j] == equal[i]) ++j;
    text += (i ? ", " : " ") + std::to_string(i) + (j - i > 1 ? "-" + std::to_string(j - 1) : "") +
            (equal[i] ? " equal" : " differ");
    i = j;
  }
  return text;
}

#ifndef DOA4_RB_HOST_TEST

extern "C" size_t doa4_fiber_table(uint32_t* out, size_t max);  // doa4_app_hooks.cpp
extern "C" void doa4_fibers_save(uint32_t* out);  // the parked fibers' host stacks (0.3.132)
extern "C" void doa4_fibers_load(uint32_t* out);

namespace {

constexpr uint32_t kPage = 1u << kPageShift;
constexpr int kSettleMs = 20;  // how long a save / load watches the stopped game for memory that changes by itself
// The D3D device: sub_82765790 allocates it with sub_827590E0(20608 bytes, 128-byte aligned) and sub_827640A0 /
// sub_8275A4F0 set it up. Its CPU fence counter is at +10396 (sub_82759CE8, the fence insert, adds 2 per fence and stamps
// the value into the resources it touches); +10384 points at the word the GPU writes each finished fence to.
constexpr uint32_t kDeviceSize = 20608;
constexpr uint32_t kDevStateBegin = 12, kDevStateEnd = 10380;  // the shader constants and render state (rounds 4-6)
// The front buffer the device holds a reference on (sub_8275AEE0, at the swap: +0x80000 on the new one's header,
// -0x80000 on this one). Round 33: left live, an odd number of rewound frames left it on the other buffer of the
// pair, and the replay's first swap took the reference off the wrong one.
constexpr uint32_t kDevFrontBuffer = 13976;
constexpr uint32_t kFenceCounter = 10396;
constexpr uint32_t kFenceWriteback = 10384;

std::atomic<uint32_t> g_device{0};

// The fibers' parked positions (doa4_app_hooks.cpp): 4 words each - buffer, lr, r1, host fiber generation.
struct FiberPos {
  uint32_t buf = 0, lr = 0, r1 = 0, gen = 0;
};
std::vector<FiberPos> Fibers() {
  std::vector<uint32_t> w(4 * 256);
  const size_t n = std::min<size_t>(doa4_fiber_table(w.data(), 256), 256);
  std::vector<FiberPos> out;
  for (size_t k = 0; k < n; ++k) out.push_back(FiberPos{w[k * 4], w[k * 4 + 1], w[k * 4 + 2], w[k * 4 + 3]});
  std::sort(out.begin(), out.end(), [](const FiberPos& a, const FiberPos& b) { return a.buf < b.buf; });
  return out;
}
// "N fibers, M moved: buf lr r1 gen -> lr r1 gen, ..." between two tables.
std::string FiberText(const std::vector<FiberPos>& was, const std::vector<FiberPos>& now, uint32_t* moved_out) {
  std::string moved;
  uint32_t n = 0, added = 0, gone = 0;
  for (const FiberPos& f : now) {
    auto it = std::find_if(was.begin(), was.end(), [&](const FiberPos& x) { return x.buf == f.buf; });
    if (it == was.end()) {
      ++added;
      continue;
    }
    if (it->lr == f.lr && it->r1 == f.r1 && it->gen == f.gen) continue;
    if (++n <= 12) {
      moved += fmt::format("{}{:08X} lr {:08X} r1 {:08X} #{} -> lr {:08X} r1 {:08X} #{}", moved.empty() ? "" : "; ",
                           f.buf, it->lr, it->r1, it->gen, f.lr, f.r1, f.gen);
    }
  }
  for (const FiberPos& f : was) {
    if (std::none_of(now.begin(), now.end(), [&](const FiberPos& x) { return x.buf == f.buf; })) ++gone;
  }
  if (moved_out) *moved_out = n + added + gone;
  return fmt::format("{} fibers, {} parked elsewhere, {} new, {} gone{}{}", now.size(), n, added, gone,
                     moved.empty() ? "" : ": ", moved);
}

struct Chunk {
  uint32_t addr = 0;  // guest address (page aligned)
  uint32_t len = 0;   // bytes (whole pages)
  size_t off = 0;     // in the buffer
};

struct Keep {  // guest bytes [lo, hi) a load leaves as they are
  uint32_t lo = 0, hi = 0;
};

// A kernel object at the save. The kernel (events, semaphores, threads, files) lives in the host, outside guest
// memory, so the snapshot does not hold it: a guest dispatcher header (an event or a critical section's waiter) carries
// only a stash of its host object's handle ("REX\0" + handle at +8 / +12, xobject.cpp GetNativeObject).
struct KObj {
  const void* ptr = nullptr;
  uint32_t type = 0;
  int32_t state = -1;  // events: signalled 1 / not 0
};

// A guest thread's stack at the save. Stacks (0x70000000-0x7EFFFFFF) are not in the snapshot's areas, yet a thread
// parked at the frame boundary keeps locals there from one frame to the next (the job workers hand pointers into
// their own frames to the work they run): the main thread's and the job workers' stacks are saved with the snapshot.
struct StackSave {
  const void* thread = nullptr;
  uint32_t tid = 0, start = 0, low = 0, high = 0, r1 = 0;
  bool main = false;
  bool parked = false;           // another guest thread, held in a system call for the save / load
  uint32_t lr = 0;               // its guest lr while held
  std::vector<uint8_t> bytes;
  std::vector<uint8_t> ctx;      // its PPC context (held threads and job workers)
};

// A guest thread other than the main thread and the job workers (the game's middleware threads, the kernel's
// callbacks): it runs on through a boundary, so the save and the load hold it while it waits in a system call -
// suspended with its host rip just after a syscall instruction, where it holds no user-mode lock and no guest state in
// flight. Round 12: with all of guest memory, the stacks and the kernel objects in the snapshot the frame 4096 crash
// stayed, and words kept changing during the save's 20 ms settle - something ran on.
struct Held {
  const void* thread = nullptr;
  HANDLE h = nullptr;
  uint32_t tid = 0, start = 0, lr = 0;
  bool held = false;
  uint64_t rip = 0;
};

struct Snap {
  SnapConfig cfg;
  unsigned char seen[kPages] = {};   // pages the game's code wrote since the session started
  unsigned char test[kPages] = {};   // pages written during the current test (both passes)
  unsigned char saved[kPages] = {};  // pages in the snapshot
  unsigned char keep_page[kPages] = {};  // pages with kept bytes in them
  int phase = 0;                     // 0 waiting, 1 first pass, 2 second pass, 3 done
  uint32_t next_at = 0;
  uint32_t tests_done = 0;
  uint32_t at = 0;
  uint32_t i = 0;  // boundaries since `at` in this pass
  uint32_t dev = 0, dev_end = 0;   // the D3D device's bytes (its heap block)
  std::vector<uint32_t> live;      // words seen changing while the game stood at a boundary (sorted, unique)
  std::vector<Keep> thread_keeps;  // the PCR and thread object of each guest thread left running (round 26)
  bool threads_fix = true;         // DOA4_NP_SNAPTEST_THREADS=restore: they go back with the snapshot as before
  std::vector<Keep> noise;         // DOA4_NP_SNAPTEST_NOISE: ranges left live and out of the comparison (round 21)
  // 0.3.148: DOA4_NP_SNAPTEST_IGNORE: ranges put back with the snapshot like the rest, only left out of the comparison.
  // Round 52 left the D3D state cache's words live: the replay then drew with the first pass's later render state
  // (a fighter's mesh torn into spikes on screen) and four rewinds differed from their first frame.
  std::vector<Keep> ignore;
  std::vector<Keep> live_keeps;    // the kept bytes a load leaves as they are (keeps without the ignored ranges)
  std::vector<uint32_t> live_new;  // found at a load: used from the next test on
  std::vector<Keep> keeps;         // this test's kept bytes: the device and the live words
  std::vector<Chunk> chunks;       // the snapshot
  std::vector<uint8_t> buf;
  std::vector<Chunk> end_chunks;   // the first pass's end (snapshot pages + pages first written in the test)
  std::vector<uint8_t> end_buf;
  std::vector<uint64_t> h1, h2;    // per boundary: hash of the snapshot's pages (kept bytes left out)
  std::vector<np::FrameInput> inputs;
  uint32_t outside = 0;            // pages written in the first pass that the snapshot does not hold
  bool full = false;               // DOA4_NP_SNAPTEST_MODE=full: every committed page of the areas, written or not
  std::vector<FiberPos> fib_save, fib_end1;
  uint32_t equal_tests = 0;
  std::vector<uint8_t> dev_save;   // the device's bytes at the save
  bool fence_rewind = false;       // DOA4_NP_SNAPTEST_FENCE=rewind: the fence counter goes back with the snapshot
  uint32_t fence_at_save = 0;
  bool dev_restore = false;        // DOA4_NP_SNAPTEST_DEVICE=restore or state: the device goes back too (some of it)
  bool dev_state_only = false;     // =state: only its render-state shadow +12..+10380 goes back; the ring and fence
                                   // half after it stays live (round 4's stable handling), the fence counter goes back
  std::vector<uint32_t> dev_extra; // DOA4_NP_SNAPTEST_DEVLIVE: more device offsets kept live in restore mode
  std::vector<uint32_t> dev_live;  // restore mode: the device offsets kept live in this test
  bool dev_listed = false;         // the full list of changed device words was logged once
  std::map<uint32_t, struct KObj> kobj_save;  // the kernel's objects at the save, by handle
  std::vector<StackSave> stacks;  // the thread stacks at the save
  struct FiberStack {
    uint32_t low = 0, size = 0;
    std::vector<uint8_t> bytes;
  };
  std::vector<FiberStack> fiber_stacks;  // the stacks no thread owns (MmCreateKernelStack: the game's fibers)
  bool host_fibers_said = false;
  bool dev_refs_fix = true;        // DOA4_NP_SNAPTEST_DEVREFS=leave
  std::vector<uint32_t> dev_refs;  // device words beyond the render state that go back: references on bound objects
  bool fibers_fix = true;                // DOA4_NP_SNAPTEST_FIBERS=leave: they are not put back
  std::vector<Held> held;          // the other guest threads, held during a save / load
  bool hold = true;                // DOA4_NP_SNAPTEST_HOLD=off: leave the other threads running
  unsigned char phys_map[kPages] = {};  // physical pages (0xA0000000-0xFFFFFFFF) the game's code wrote, at the save
  std::vector<Chunk> phys_chunks;  // their contents at the save (outside the snapshot proper: reported at a load)
  std::vector<uint8_t> phys_buf;
  bool phys_restore = false;       // DOA4_NP_SNAPTEST_PHYS=restore: they go back with the snapshot too
  // 0.3.151: DOA4_NP_SNAPTEST_PHYS_MAXRUN=<KB>: a run of written physical pages longer than this is left out of the
  // copy (and so of the restore). Round 56: without physical memory put back, the second rewind differed from its
  // first replayed frame (the D3D allocator's words in 400E7xxx) and the game then crashed in the D3D library; the
  // big runs are the frame's dynamic buffers (8 runs of 600-840 KB in 0xBD000000-0xBFFFFFFF), the small ones
  // (0xF...) look like the device's own blocks. 0: no limit.
  uint32_t phys_max_run = 0;
  uint32_t phys_runs_left = 0;
  uint64_t phys_bytes_left = 0;
  bool audio_rewind = true;        // the audio lockstep's counters go back (DOA4_NP_SNAPTEST_AUDIO=leave: they don't)
  bool xma_rewind = true;          // the SDK's XMA decoder state goes back (DOA4_NP_SNAPTEST_XMA=leave: it doesn't)
  bool xma_saved = false;
  bool stacks_fix = true;          // DOA4_NP_SNAPTEST_STACKS=leave: only report the stacks, put none back
  bool regs_fix = true;            // DOA4_NP_SNAPTEST_REGS=leave: the main thread's registers are not put back
  std::vector<uint8_t> regs;       // the main thread's PPCContext at the save (sizeof(::PPCContext) bytes)
  bool heaps_fix = true;           // DOA4_NP_SNAPTEST_HEAPS=leave: the physical heaps' page tables are not put back
  struct HeapTable {
    uint32_t addr = 0;             // an address in the heap (LookupHeap), 0 for the physical heap itself
    std::vector<uint64_t> table;   // its page table at the save
    uint32_t unreserved = 0;
  };
  std::vector<HeapTable> heaps;
  std::vector<HeapTable> heaps_end;  // the same tables at the end of the first pass (against the replay's end)
  bool mask_stashes = true;        // DOA4_NP_SNAPTEST_STASHES=hash: the SDK's handle stashes are hashed as they are
  // Round 44: the cloth job (thread start 82370638) runs on 4 workers at once in lanes, and sub_82359578 links each
  // item's record to list heads in its own stack frame (r1+128, +176, +224, +272). The link is reset when the record is
  // used again, so it is stale between frames, but which worker took the item - and so which stack the address is in -
  // differs from run to run. An address into one of these stacks is hashed and compared as its offset from that
  // stack's top (DOA4_NP_SNAPTEST_WSTACKS=hash: as it is).
  bool mask_wstacks = true;
  // 0.3.143: round 45's saves spent ~40 ms of their ~50 ms asking Windows (VirtualQuery) which of the marked pages are
  // committed, the same 632 runs each time. The list is kept and used again while the marked pages and the heaps'
  // page tables (allocations and protection) are the same as when it was made (DOA4_NP_SNAPTEST_PAGELIST=fresh: made
  // each save). Each save in the harness also makes the list fresh afterwards and reports any difference.
  bool pagelist_cache = true;
  struct PageList {
    bool valid = false;
    std::vector<unsigned char> map;
    std::vector<HeapTable> heaps;
    std::vector<Chunk> chunks;
    size_t bytes = 0;
  } pagelist;
  uint32_t pagelist_hits = 0, pagelist_misses = 0, pagelist_bad = 0;
  uint32_t pagelist_new_marks = 0, pagelist_new_heaps = 0;  // why a kept list could not be used
  // 0.3.153 (milestone 3: a save every frame): a rollback saves at every frame, so a save has to hold only what was
  // written since the frame before. delta: the pages marked since the last boundary. At each boundary of a first pass
  // those pages are copied (timed, and counted) as a per-frame save would. At the load, the pages that differ from the
  // save are checked against the marks (a page changed by something other than the game's code would be missed by a
  // save of marked pages), and with DOA4_NP_SNAPTEST_DELTA=restore the load copies back only the pages marked since
  // the save.
  unsigned char delta[kPages] = {};
  bool delta_restore = false;
  std::vector<uint8_t> delta_buf;
  std::vector<std::pair<uint32_t, float>> delta_test;   // this test's per-frame saves: pages, ms
  std::vector<float> delta_pages_all, delta_ms_all;     // all tests'
  uint32_t unmarked_pages = 0, changed_pages = 0, delta_restored_pages = 0, loads = 0;
  // 0.3.154: DOA4_NP_SNAPTEST_CHAIN=<k>: a save at every frame. After the test's full save, each of the first k frames
  // of the first pass ends with a frame save: the pages marked since the save before go into the snapshot's buffer in
  // place (a page the snapshot did not hold is added to it), and everything else a save holds (device, clocks, audio,
  // XMA, kernel objects, stacks, fibers, heap tables, registers) is taken again. The snapshot is then the state
  // entering frame at+k, and the load at the end of the pass rewinds to there: frames at+k .. at+frames-1 are replayed
  // and compared. base_i: the frames between the test's first save and the snapshot.
  uint32_t chain = 0;
  uint32_t base_i = 0;
  std::vector<float> frame_save_ms, frame_save_pages;
  uint32_t frame_save_new_pages = 0;
  // 0.3.146: round 48 found 1 page per run first written during a first pass (0x4021B000, 0x82CE9000), which the
  // snapshot cannot put back. DOA4_NP_SNAPTEST_XEXDATA=all also saves every committed, writable page of the XEX
  // (0x82000000 heap) whether written yet or not; the report of such pages now says what the heap table held at the save.
  bool xex_all = false;
  uint32_t xex_pages = 0;
  // 0.3.147: round 49 showed both such pages committed and writable at the save, only not yet written by the game's
  // code since the session started. Such a page holds what it held then, so at the first save every committed,
  // writable page of the areas not yet written is copied once (the base image), and a load puts back from it any page
  // the first pass wrote first (DOA4_NP_SNAPTEST_BASE=off: not).
  bool base_image = true;
  bool base_taken = false;
  std::vector<Chunk> base_chunks;
  std::vector<uint8_t> base_buf;
  uint32_t base_restored = 0, base_missing = 0;
  std::vector<float> step_ms[3][kLoopSteps];  // 0.3.149: [other, first pass, second pass][main loop step]
  // 0.3.150: the calls sub_824F4878 made: this frame's sums, then per kind of frame each callee's per-frame sums
  std::vector<std::pair<uint32_t, double>> call_now;
  std::map<uint32_t, std::vector<float>> call_ms[3];
  uint32_t call_frames[3] = {};  // pages put back from it at loads, and ones it did not hold
  std::vector<std::pair<uint32_t, uint32_t>> wstacks;  // [low, high) of the 82370638 workers' stacks, at the save
  bool kobj_fix = true;            // DOA4_NP_SNAPTEST_KOBJ=leave: only report the kernel objects, change nothing
  uint32_t diff_at = 1;            // DOA4_NP_SNAPTEST_DIFFAT: the boundary whose differing words are listed (1-based)
  std::vector<Chunk> b1_chunks;    // the first pass at boundary diff_at (1: the earliest point a difference can show)
  std::vector<uint8_t> b1_buf;
};

Snap& G() {
  static Snap* s = new Snap();  // ~4 MB of maps: made on first use (only in a SnapTest run)
  return *s;
}

// While other guest threads are held (HoldOthers), lines wait here: a held thread may have been stopped inside the
// logger's own write.
std::vector<std::string>* g_defer = nullptr;

void Out(const std::string& line) {
  if (g_defer) g_defer->push_back(line);
  else np::LogLine("[doa4][RB] snaptest: " + line);
}

void FlushDeferred() {
  std::vector<std::string>* d = g_defer;
  g_defer = nullptr;
  if (!d) return;
  for (const std::string& l : *d) Out(l);
  delete d;
}

double MsSince(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

// The SDK maps the 0xE0000000 heap (physical memory in 4 KB pages: the XMA context array, small physical allocations)
// 4 KB further on in the host (its host_address_offset; GuestPtr below).
constexpr uint32_t HostOff(uint64_t a) { return a >= 0xE0000000u ? 0x1000u : 0u; }

// Calls fn(addr, len) for the committed, writable parts of [addr, addr + len) of guest memory.
template <typename Fn>
void ForCommitted(uint8_t* base, uint32_t addr, uint32_t len, Fn&& fn) {
  const uint64_t end = uint64_t(addr) + len;
  uint64_t a = addr;
  while (a < end) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(base + a + HostOff(a), &mbi, sizeof mbi)) return;
    const uint64_t region_end =
        uint64_t(reinterpret_cast<uint8_t*>(mbi.BaseAddress) - base) + uint64_t(mbi.RegionSize) - HostOff(a);
    const uint64_t b = std::min(end, region_end);
    if (b <= a) return;
    const DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (mbi.State == MEM_COMMIT && (mbi.Protect & writable) && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
      fn(uint32_t(a), uint32_t(b - a));
    }
    a = b;
  }
}

// Calls fn(addr, len) for the parts of [addr, addr + len) outside the kept bytes.
template <typename Fn>
void ForUnkept(const Snap& s, uint32_t addr, uint32_t len, Fn&& fn) {
  uint64_t a = addr;
  const uint64_t end = uint64_t(addr) + len;
  auto it = std::lower_bound(s.keeps.begin(), s.keeps.end(), addr, [](const Keep& k, uint32_t x) { return k.hi <= x; });
  while (a < end) {
    if (it == s.keeps.end() || it->lo >= end) {
      fn(uint32_t(a), uint32_t(end - a));
      return;
    }
    if (it->lo > a) fn(uint32_t(a), uint32_t(it->lo - a));
    a = std::max<uint64_t>(a, it->hi);
    ++it;
  }
}

bool Kept(const Snap& s, uint32_t addr) {
  if (!s.keep_page[addr >> kPageShift]) return false;
  auto it = std::lower_bound(s.keeps.begin(), s.keeps.end(), addr, [](const Keep& k, uint32_t x) { return k.hi <= x; });
  return it != s.keeps.end() && it->lo <= addr;
}

void BuildKeeps(Snap& s) {
  s.keeps.clear();
  const auto Merge = [](std::vector<Keep> v) {
    std::sort(v.begin(), v.end(), [](const Keep& a, const Keep& b) { return a.lo < b.lo; });
    std::vector<Keep> m;
    for (const Keep& k : v) {
      if (!m.empty() && k.lo <= m.back().hi) m.back().hi = std::max(m.back().hi, k.hi);
      else m.push_back(k);
    }
    return m;
  };
  if (s.dev_end > s.dev) s.keeps.push_back(Keep{s.dev, s.dev_end});  // restore mode writes it back after the load
  for (uint32_t w : s.live) s.keeps.push_back(Keep{w, w + 4});
  for (const Keep& k : s.noise) s.keeps.push_back(k);
  for (const Keep& k : s.thread_keeps) s.keeps.push_back(k);
  s.live_keeps = Merge(s.keeps);
  for (const Keep& k : s.ignore) s.keeps.push_back(k);
  std::sort(s.keeps.begin(), s.keeps.end(), [](const Keep& a, const Keep& b) { return a.lo < b.lo; });
  std::vector<Keep> merged;
  for (const Keep& k : s.keeps) {
    if (!merged.empty() && k.lo <= merged.back().hi) merged.back().hi = std::max(merged.back().hi, k.hi);
    else merged.push_back(k);
  }
  s.keeps = std::move(merged);
  std::memset(s.keep_page, 0, sizeof s.keep_page);
  for (const Keep& k : s.keeps) {
    for (uint32_t p = k.lo >> kPageShift; p <= (k.hi - 1) >> kPageShift; ++p) s.keep_page[p] = 1;
  }
}

// Folds the pages marked since the last boundary into seen / test and clears the map.
void FoldMarks(Snap& s) {
  const uint64_t* words = reinterpret_cast<const uint64_t*>(doa4_wmap);
  for (uint32_t w = 0; w < kPages / 8; ++w) {
    if (!words[w]) continue;
    for (uint32_t k = 0; k < 8; ++k) {
      const uint32_t page = w * 8 + k;
      if (!doa4_wmap[page]) continue;
      doa4_wmap[page] = 0;
      s.seen[page] = 1;
      s.test[page] = 1;
      s.delta[page] = 1;
    }
  }
}

// Copies the committed parts of the marked pages into chunks / buf.
size_t Capture(uint8_t* base, const unsigned char* map, std::vector<Chunk>* chunks, std::vector<uint8_t>* buf) {
  chunks->clear();
  size_t bytes = 0;
  for (const Range& r : Runs(map, kPages)) {
    ForCommitted(base, r.first_page << kPageShift, r.pages << kPageShift, [&](uint32_t a, uint32_t n) {
      chunks->push_back(Chunk{a, n, bytes});
      bytes += n;
    });
  }
  if (buf->size() < bytes) buf->resize(bytes);
  for (const Chunk& c : *chunks) std::memcpy(buf->data() + c.off, base + c.addr + HostOff(c.addr), c.len);
  return bytes;
}

// The SDK's handle stash in a guest dispatcher header ("REX\0" then the host handle, xobject.cpp StashHandle) is only
// read by the SDK. A stash the load had to clear (its handle now names another object) is made again with a new
// handle at the object's next use, so the hash and the word lists see the signature and the word after it as zero
// (round 25; DOA4_NP_SNAPTEST_STASHES=hash: as they are).
bool IsStashSig(const uint8_t* p) { return p[0] == 0x52 && p[1] == 0x45 && p[2] == 0x58 && p[3] == 0x00; }

uint32_t BeWord(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

// A big-endian word that points into a cloth worker's stack, as its offset from that stack's top (tagged so it cannot
// equal an ordinary value of the same number); otherwise the word itself.
bool WStackWord(const Snap& s, uint32_t v, uint32_t* canon) {
  if ((v >> 28) != 7) return false;
  for (const auto& r : s.wstacks) {
    if (v >= r.first && v < r.second) {
      *canon = 0x5A000000u | (r.second - v);
      return true;
    }
  }
  return false;
}

uint64_t Hash(const Snap& s, uint8_t* base) {
  uint64_t h = 0;
  thread_local std::vector<uint8_t> scratch;
  for (const Chunk& c : s.chunks) {
    ForUnkept(s, c.addr, c.len, [&](uint32_t a, uint32_t n) {
      const uint8_t* p = base + a;
      if (s.mask_wstacks && !s.wstacks.empty()) {
        bool any = false;
        uint32_t c = 0;
        for (uint32_t o = 0; o + 4 <= n && !any; o += 4) any = p[o] == 0x70 && WStackWord(s, BeWord(p + o), &c);
        if (any) {
          scratch.assign(p, p + n);
          for (uint32_t o = 0; o + 4 <= n; o += 4) {
            if (p[o] != 0x70 || !WStackWord(s, BeWord(p + o), &c)) continue;
            scratch[o] = uint8_t(c >> 24);
            scratch[o + 1] = uint8_t(c >> 16);
            scratch[o + 2] = uint8_t(c >> 8);
            scratch[o + 3] = uint8_t(c);
          }
          p = scratch.data();
        }
      }
      if (s.mask_stashes) {
        bool any = false;
        for (uint32_t o = 0; o + 4 <= n && !any; o += 4) any = IsStashSig(p + o);
        if (any) {
          if (p != scratch.data()) scratch.assign(p, p + n);
          for (uint32_t o = 0; o + 4 <= n; o += 4) {
            if (!IsStashSig(p + o)) continue;
            std::memset(scratch.data() + o, 0, std::min<uint32_t>(8, n - o));
          }
          p = scratch.data();
        }
      }
      h = XXH3_64bits_withSeed(p, n, h);
    });
  }
  return h;
}

// The words of the chunks that differ between the copy and memory now (kept bytes left out when skip_kept).
std::vector<uint32_t> ChangedWords(const Snap& s, uint8_t* base, const std::vector<Chunk>& chunks,
                                   const std::vector<uint8_t>& copy, bool skip_kept) {
  std::vector<uint32_t> out;
  for (const Chunk& c : chunks) {
    for (uint32_t o = 0; o < c.len; o += kPage) {
      const uint8_t* was = copy.data() + c.off + o;
      const uint8_t* now = base + c.addr + HostOff(c.addr) + o;
      if (std::memcmp(was, now, kPage) == 0) continue;
      for (uint32_t w = 0; w < kPage; w += 4) {
        if (std::memcmp(was + w, now + w, 4) == 0) continue;
        if (s.mask_wstacks) {
          uint32_t c1 = 0, c2 = 0;
          if (WStackWord(s, BeWord(was + w), &c1) && WStackWord(s, BeWord(now + w), &c2) && c1 == c2) continue;
        }
        if (s.mask_stashes) {
          if (IsStashSig(was + w) || IsStashSig(now + w)) continue;
          if (o + w >= 4 && (IsStashSig(was + w - 4) || IsStashSig(now + w - 4))) continue;
        }
        const uint32_t addr = c.addr + o + w;
        if (skip_kept && Kept(s, addr)) continue;
        out.push_back(addr);
      }
    }
  }
  return out;
}

std::string PagesText(const std::vector<uint32_t>& words, size_t max) {
  std::vector<unsigned char> map(kPages, 0);
  for (uint32_t w : words) map[w >> kPageShift] = 1;
  std::string text;
  for (const Range& r : Ranges(map.data(), kPages, max)) text += (text.empty() ? "" : ", ") + RangeText(r);
  return text;
}

void AddLive(std::vector<uint32_t>* live, const std::vector<uint32_t>& words) {
  live->insert(live->end(), words.begin(), words.end());
  std::sort(live->begin(), live->end());
  live->erase(std::unique(live->begin(), live->end()), live->end());
}

uint32_t Be16(const uint8_t* p) { return (uint32_t(p[0]) << 8) | p[1]; }

// The store watch (round 16): the generated code's stores call doa4_wwatch_hit for a page marked in doa4_wwatch
// (REX_WHIT in dead_or_alive_4_init.h, after the store; for the vector stores and dcbz before it, n 0). Armed in the
// first test only: from the save to the first pass's first boundary, and from the start of the load to the replay's
// first boundary. Each hit on a watched range is logged with the guest thread, the generated function, its lr and
// the return addresses up the back chain, so the two passes' writers of a word that differs can be compared.
struct WatchRange {
  uint32_t lo, hi;
};
struct WatchHit {
  uint32_t addr, n, value, lr, tid, chain[5];
  int chain_n;
  const char* fn;
};
std::vector<WatchRange> g_watch;     // set once (main thread) before any arming
std::atomic<int> g_watch_armed{0};
std::atomic<uint8_t*> g_watch_base{nullptr};   // 0 off, 1 the first pass's first frame, 2 the replay's (and the load before it)
std::mutex g_watch_mu;
std::vector<WatchHit> g_watch_hits;  // under g_watch_mu
std::vector<uint32_t> g_watch_repeat;  // under g_watch_mu: per hit, the stores folded into it (same word, thread, lr, value)
uint32_t g_watch_dropped = 0;        // under g_watch_mu
constexpr size_t kWatchMaxHits = 400;
uint32_t g_watch_test = 1;           // DOA4_NP_SNAPTEST_WATCH_TEST: the test the watch is armed in (1-based)
bool g_watch_all = false;            // DOA4_NP_SNAPTEST_WATCH_FRAMES=all: every frame of that test, not just the first

bool WatchStackReadable(const uint8_t* p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi = {};
  if (VirtualQuery(p, &mbi, sizeof mbi) != sizeof mbi) return false;
  if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
  return p + n <= static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

}  // namespace
}  // namespace doa4::rb

extern "C" unsigned char doa4_wwatch[1u << 20];

// The store census (0.3.139, DOA4_NP_SNAPTEST_CENSUS=<frame>): for 4 frames every page is marked in doa4_wwatch, and
// each store is counted by the thread that made it - which pages, from which functions. Round 40: of the 8.8 ms a
// fight frame's job workers take one at a time, one worker (thread start 82370638) takes 6 ms and another
// (8234A160) 1.3 ms; a replayed frame can leave a job out only if what it writes is not the game's state.
namespace doa4::rb {
namespace {
struct CensusT {
  uint32_t tid = 0;
  uint64_t stores = 0;
  std::vector<uint64_t> bits = std::vector<uint64_t>(1u << 14);
  std::unordered_map<const char*, uint64_t> fns;
};
std::mutex g_census_mu;
std::vector<std::unique_ptr<CensusT>> g_census;
std::atomic<bool> g_census_on{false};
thread_local CensusT* t_census = nullptr;
std::vector<uint8_t> g_census_keep;  // doa4_wwatch as it was

void CensusHit(uint32_t addr, const char* fn) {
  CensusT* c = t_census;
  if (!c) {
    auto* t = rex::system::XThread::GetCurrentThread();
    std::lock_guard<std::mutex> lock(g_census_mu);
    g_census.push_back(std::make_unique<CensusT>());
    c = t_census = g_census.back().get();
    c->tid = t ? t->thread_id() : 0;
  }
  ++c->stores;
  c->bits[addr >> 18] |= 1ull << ((addr >> 12) & 63);
  ++c->fns[fn];
}

void CensusReport(uint32_t frames) {
  std::lock_guard<std::mutex> lock(g_census_mu);
  std::sort(g_census.begin(), g_census.end(), [](const auto& a, const auto& b) { return a->stores > b->stores; });
  Out(fmt::format("store census over {} frames: {} threads stored", frames, g_census.size()));
  for (const auto& c : g_census) {
    static const struct { uint32_t lo, hi; const char* name; } kAreas[] = {
        {0x00000, 0x40000, "low heap"}, {0x40000, 0x70000, "heap 4"}, {0x70000, 0x80000, "stacks"},
        {0x80000, 0xA0000, "XEX"},      {0xA0000, 0x100000, "physical"}};
    std::string t;
    for (const auto& a : kAreas) {
      uint32_t pages = 0, runs = 0;
      std::string list;
      for (uint32_t p = a.lo; p < a.hi; ++p) {
        if (!(c->bits[p >> 6] >> (p & 63) & 1)) continue;
        uint32_t q = p;
        while (q + 1 < a.hi && (c->bits[(q + 1) >> 6] >> ((q + 1) & 63) & 1)) ++q;
        pages += q - p + 1;
        if (++runs <= 14) list += fmt::format(" {:05X}+{}", p, q - p + 1);
        p = q;
      }
      if (pages) t += fmt::format("; {} {} pages in {} runs:{}{}", a.name, pages, runs, list, runs > 14 ? " ..." : "");
    }
    std::vector<std::pair<const char*, uint64_t>> f(c->fns.begin(), c->fns.end());
    std::sort(f.begin(), f.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string top;
    for (size_t i = 0; i < f.size() && i < 8; ++i) top += fmt::format(" {} {}", f[i].first, f[i].second / frames);
    Out(fmt::format("  tid {}: {} stores a frame from {} functions{}; most from (a frame):{}", c->tid,
                    c->stores / frames, f.size(), t, top));
  }
}

void CensusStep(uint32_t frame) {
  static const uint32_t at = [] {
    const char* e = std::getenv("DOA4_NP_SNAPTEST_CENSUS");
    return e && *e ? uint32_t(std::strtoul(e, nullptr, 10)) : 0u;
  }();
  constexpr uint32_t kFrames = 4;
  if (!at) return;
  if (frame == at) {
    g_census_keep.assign(doa4_wwatch, doa4_wwatch + sizeof doa4_wwatch);
    std::memset(doa4_wwatch, 1, sizeof doa4_wwatch);
    g_census_on.store(true, std::memory_order_release);
  } else if (frame == at + kFrames && g_census_on.load(std::memory_order_acquire)) {
    g_census_on.store(false, std::memory_order_release);
    std::memcpy(doa4_wwatch, g_census_keep.data(), sizeof doa4_wwatch);
    CensusReport(kFrames);
  }
}
}  // namespace
}  // namespace doa4::rb

extern "C" void doa4_wwatch_hit(unsigned int addr, unsigned int n, void* vctx, const char* fn) {
  using namespace doa4::rb;
  if (g_census_on.load(std::memory_order_relaxed)) CensusHit(addr, fn);
  if (!g_watch_armed.load(std::memory_order_acquire)) return;
  const uint32_t end = addr + (n ? n : 128);  // a vector store or dcbz: up to a cache line
  bool in = false;
  for (const WatchRange& r : g_watch) in = in || (addr < r.hi && end > r.lo);
  if (!in) return;
  auto* ctx = static_cast<::PPCContext*>(vctx);
  uint8_t* base = g_watch_base.load(std::memory_order_acquire);
  if (!base) return;
  WatchHit h = {};
  h.addr = addr;
  h.n = n;
  h.fn = fn;
  h.lr = uint32_t(ctx->lr);
  auto* t = rex::system::XThread::GetCurrentThread();
  h.tid = t ? t->thread_id() : 0;
  if (n == 4) h.value = Be32(base + addr);
  else if (n == 2) h.value = Be16(base + addr);
  else if (n == 1) h.value = base[addr];
  else if (n == 8) h.value = Be32(base + addr + 4);
  uint32_t sp = ctx->r1.u32;
  while (h.chain_n < 5 && sp >= 0x70000000u && sp < 0x7F000000u && WatchStackReadable(base + sp, 4)) {
    const uint32_t up = Be32(base + sp);
    if (up <= sp || up >= 0x7F000000u || up - sp > 0x100000u || !WatchStackReadable(base + up - 8, 4)) break;
    h.chain[h.chain_n++] = Be32(base + up - 8);
    sp = up;
  }
  std::lock_guard<std::mutex> lock(g_watch_mu);
  if (!g_watch_hits.empty()) {
    const WatchHit& b = g_watch_hits.back();
    if (b.addr == h.addr && b.n == h.n && b.tid == h.tid && b.lr == h.lr && b.value == h.value) {
      ++g_watch_repeat.back();
      return;
    }
  }
  if (g_watch_hits.size() < kWatchMaxHits) {
    g_watch_hits.push_back(h);
    g_watch_repeat.push_back(0);
  } else {
    ++g_watch_dropped;
  }
}

namespace doa4::rb {
namespace {

void WatchSetup() {
  static bool done = false;
  if (done) return;
  done = true;
  const char* env = std::getenv("DOA4_NP_SNAPTEST_WATCH");
  std::string spec = env && *env ? env : "400D72F0-400D7380,400E8098-400E80A0,400E67C8-400E67D0";
  if (spec == "off") return;
  if (const char* t = std::getenv("DOA4_NP_SNAPTEST_WATCH_TEST")) {
    const unsigned long v = std::strtoul(t, nullptr, 10);
    if (v >= 1) g_watch_test = uint32_t(v);
  }
  const char* fr = std::getenv("DOA4_NP_SNAPTEST_WATCH_FRAMES");
  g_watch_all = fr && std::string(fr) == "all";
  size_t i = 0;
  while (i < spec.size()) {
    size_t j = spec.find(',', i);
    if (j == std::string::npos) j = spec.size();
    const std::string item = spec.substr(i, j - i);
    const size_t dash = item.find('-');
    if (dash != std::string::npos) {
      const uint32_t lo = uint32_t(std::strtoul(item.substr(0, dash).c_str(), nullptr, 16));
      const uint32_t hi = uint32_t(std::strtoul(item.substr(dash + 1).c_str(), nullptr, 16));
      if (hi > lo) g_watch.push_back({lo, hi});
    }
    i = j + 1;
  }
  std::string t;
  for (const WatchRange& r : g_watch) {
    t += fmt::format(" {:08X}-{:08X}", r.lo, r.hi);
    for (uint32_t p = r.lo >> 12; p <= (r.hi - 1) >> 12; ++p) doa4_wwatch[p] = 1;
  }
  Out(fmt::format("store watch on (test {}'s {} in both passes):{}", g_watch_test,
                  g_watch_all ? "frames" : "first frame", t.empty() ? std::string(" nothing") : t));
}

void WatchArm(int pass, uint8_t* base) {
  if (g_watch.empty()) return;
  g_watch_base.store(base, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(g_watch_mu);
    g_watch_hits.clear();
    g_watch_repeat.clear();
    g_watch_dropped = 0;
  }
  g_watch_armed.store(pass, std::memory_order_release);
}

void WatchReport(uint8_t* base, const char* what) {
  if (!g_watch_armed.load(std::memory_order_acquire)) return;
  g_watch_armed.store(0, std::memory_order_release);
  std::vector<WatchHit> hits;
  std::vector<uint32_t> repeat;
  uint32_t dropped;
  {
    std::lock_guard<std::mutex> lock(g_watch_mu);
    hits.swap(g_watch_hits);
    repeat.swap(g_watch_repeat);
    dropped = g_watch_dropped;
  }
  size_t total = dropped;
  for (uint32_t r : repeat) total += 1 + r;
  Out(fmt::format("store watch, {}: {} stores{}", what, total,
                  dropped ? fmt::format(" ({} not listed)", dropped) : std::string()));
  for (size_t k = 0; k < hits.size(); ++k) {
    const WatchHit& h = hits[k];
    std::string chain;
    for (int c = 0; c < h.chain_n; ++c) chain += fmt::format(" {:08X}", h.chain[c]);
    Out(fmt::format("  {:08X} {} {} tid {} {} lr {:08X} chain{}{}", h.addr,
                    h.n ? fmt::format("n{}", h.n) : std::string("vec"),
                    h.n ? fmt::format("={:08X}", h.value) : std::string("-"), h.tid, h.fn ? h.fn : "?", h.lr, chain,
                    repeat[k] ? fmt::format(" (x{})", repeat[k] + 1) : std::string()));
  }
  std::string now;
  for (const WatchRange& r : g_watch) {
    now += fmt::format(" {:08X}:", r.lo);
    for (uint32_t a = r.lo; a + 4 <= r.hi && a < r.lo + 64; a += 4) now += fmt::format(" {:08X}", Be32(base + a));
  }
  Out(fmt::format("store watch, {}: the words now:{}", what, now));
}


// The device's bytes: [device, device + kDeviceSize) (the size its allocation asks for).
void FindDevice(Snap& s, uint8_t* base) {
  const uint32_t dev = g_device.load(std::memory_order_acquire);
  if (!dev || s.dev) return;
  s.dev = dev;
  s.dev_end = dev + kDeviceSize;
  const uint32_t raw = Be32(base + dev - 4);  // an aligned allocation keeps the block it came from just before it
  if (s.dev_restore) {
    std::string extra;
    for (uint32_t o : s.dev_extra) extra += fmt::format(" +{}", o);
    Out(fmt::format("the D3D device {:08X}-{:08X} ({} bytes; aligned block from {:08X}) goes back with the snapshot "
                    "(DOA4_NP_SNAPTEST_DEVICE={}) except {}{}{}; its fence counter goes back too",
                    dev, s.dev_end, kDeviceSize, raw, s.dev_state_only ? "state" : "restore",
                    s.dev_state_only ? fmt::format("outside its render state +{}..+{}", kDevStateBegin, kDevStateEnd)
                                     : std::string("its ring words (+0 +4 +8 and the words that moved with the ring)"),
                    extra.empty() ? "" : " and (DOA4_NP_SNAPTEST_DEVLIVE)", extra));
    return;
  }
  Out(fmt::format("the D3D device {:08X}-{:08X} ({} bytes; aligned block from {:08X}) keeps its current bytes at a "
                  "load{}",
                  dev, s.dev_end, kDeviceSize, raw,
                  s.fence_rewind ? " except its fence counter, which goes back with the snapshot "
                                   "(DOA4_NP_SNAPTEST_FENCE=rewind)"
                                 : ""));
}

// Restore mode, at a load: the device words that must stay as they are: the ring pointers (+0 write, +4 limit,
// +8 guarantee: the GPU reads the ring on from where it is) and every word that moved with the ring since the save
// (the same distance as +0, within 1 MB: copies of ring addresses in their 0xA/0xB/0xC/0xD forms), plus
// DOA4_NP_SNAPTEST_DEVLIVE. A ring address looks like a small negative float (0xBE...), so the value alone cannot tell.
void ClassifyDeviceLive(Snap& s, uint8_t* base) {
  s.dev_live.clear();
  s.dev_refs.clear();
  if (!s.dev || !s.dev_restore || s.dev_save.size() != kDeviceSize) return;
  const uint32_t delta = Be32(base + s.dev) - Be32(s.dev_save.data());
  for (uint32_t o = 0; o + 4 <= kDeviceSize; o += 4) {
    const uint32_t was = Be32(s.dev_save.data() + o), now = Be32(base + s.dev + o);
    const int32_t off = int32_t(now - was - delta);
    const bool moved = was != now && delta != 0 && off > -(1 << 20) && off < (1 << 20);
    // Round 33: beyond the render state the device holds references on what is bound (the front buffer at
    // +13976, the shaders at +20456...). Left live, the replay's first set call released the object the FIRST
    // pass had bound last instead of the one the restored memory counts a reference for: its count reached 0,
    // it was freed while in use, and the game crashed (frames 5264 and 5946, where the bound objects change).
    // So a word there that held a game-heap pointer (or null) at the save and holds another now goes back too.
    // Ring addresses are 0xA/0xB/0xC ones and counters are small, so neither is taken for one.
    const auto heap_ref = [](uint32_t v) { return v == 0 || (v >= 0x40000000u && v < 0x50000000u && !(v & 3)); };
    const bool ref_slot = s.dev_refs_fix && o > 8 && was != now && heap_ref(was) && heap_ref(now);
    if (ref_slot && s.dev_state_only && (o < kDevStateBegin || o >= kDevStateEnd)) s.dev_refs.push_back(o);
    const bool outside_state = s.dev_state_only && (o < kDevStateBegin || o >= kDevStateEnd) && o != kDevFrontBuffer && !ref_slot;
    if (o <= 8 || (!s.dev_state_only && moved) || outside_state || std::find(s.dev_extra.begin(), s.dev_extra.end(), o) != s.dev_extra.end()) {
      s.dev_live.push_back(o);
    }
  }
}

std::string DevLiveText(const Snap& s, uint8_t* base) {
  std::string t;
  for (uint32_t o : s.dev_live) t += fmt::format(" +{}={:08X}", o, Be32(base + s.dev + o));
  return t;
}

uint8_t* GuestPtr(uint8_t* base, uint32_t addr) { return base + addr + (addr >= 0xE0000000u ? 0x1000u : 0u); }

struct Fence {
  uint32_t issued = 0;     // the device's counter: the next fence (the last one issued is 2 below)
  uint32_t wb_addr = 0;    // where the GPU writes the last finished fence
  uint32_t finished = 0;
  bool idle() const { return !wb_addr || int32_t(issued - finished) <= 2; }
};
Fence ReadFence(const Snap& s, uint8_t* base) {
  Fence f;
  if (!s.dev) return f;
  f.issued = Be32(base + s.dev + kFenceCounter);
  f.wb_addr = Be32(base + s.dev + kFenceWriteback);
  if (f.wb_addr) f.finished = Be32(GuestPtr(base, f.wb_addr));
  return f;
}
// Waits (up to max_ms) until the GPU has finished every fence the device issued. Returns the ms waited, -1 on timeout.
double WaitGpu(const Snap& s, uint8_t* base, int max_ms) {
  const auto t0 = std::chrono::steady_clock::now();
  while (!ReadFence(s, base).idle()) {
    if (MsSince(t0) >= max_ms) return -1;
    Sleep(0);
  }
  return MsSince(t0);
}

void Put32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}

// The value a copy holds at addr (0 when the copy does not hold it).
uint32_t CopyValue(const std::vector<Chunk>& chunks, const std::vector<uint8_t>& buf, uint32_t addr) {
  auto it = std::upper_bound(chunks.begin(), chunks.end(), addr, [](uint32_t a, const Chunk& c) { return a < c.addr; });
  if (it == chunks.begin()) return 0;
  --it;
  if (addr < it->addr || addr + 4 > it->addr + it->len) return 0;
  return Be32(buf.data() + it->off + (addr - it->addr));
}

// "ADDR old->new, ..." for the first `max` words.
std::string WordsText(uint8_t* base, const std::vector<uint32_t>& words, const std::vector<Chunk>& chunks,
                      const std::vector<uint8_t>& buf, size_t max) {
  std::string t;
  for (size_t k = 0; k < words.size() && k < max; ++k) {
    t += fmt::format("{}{:08X} {:08X}->{:08X}", k ? ", " : "", words[k], CopyValue(chunks, buf, words[k]),
                     Be32(base + words[k]));
  }
  if (words.size() > max) t += fmt::format(", ... ({} more)", words.size() - max);
  return t;
}

// The snapshot's pages and the pages written so far in this test (in the areas the snapshot covers), copied now.
void CaptureTestPages(Snap& s, uint8_t* base, std::vector<Chunk>* chunks, std::vector<uint8_t>* buf, uint32_t* outside) {
  std::vector<unsigned char> map(s.saved, s.saved + kPages);
  uint32_t n = 0;
  for (uint32_t p = 0; p < kPages; ++p) {
    if (s.test[p] && !s.saved[p] && SnapPage(p, 0, 0)) {
      map[p] = 1;
      ++n;
    }
  }
  if (outside) *outside = n;
  Capture(base, map.data(), chunks, buf);
}

// The stacks of the main thread and the job workers: [stack end, stack base) from each thread's guest PCR.
bool InSyscall(uint64_t rip) {
  if (rip < 2) return false;
  MEMORY_BASIC_INFORMATION mbi = {};
  if (VirtualQuery(reinterpret_cast<const void*>(rip - 2), &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
  if (mbi.State != MEM_COMMIT || !(mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE))) return false;
  const uint8_t* p = reinterpret_cast<const uint8_t*>(rip - 2);
  return p[0] == 0x0F && p[1] == 0x05;
}

// Holds every guest thread but the main thread and the job workers, each once it waits in a system call (up to
// 300 ms in all); the ones that never do run on and are reported.
void HoldOthers(Snap& s, const char* when) {
  s.held.clear();
  if (!g_defer) g_defer = new std::vector<std::string>();
  auto* ks = rex::system::kernel_state();
  if (!ks || !s.hold) return;
  auto* me = rex::system::XThread::GetCurrentThread();
  static bool host_listed = false;
  std::string host;
  for (auto& o : ks->object_table()->GetAllObjects()) {
    if (!o || o->type() != rex::system::XObject::Type::Thread) continue;
    auto* t = static_cast<rex::system::XThread*>(o.get());
    if (t != me && !t->is_guest_thread()) host += fmt::format(" {} '{}'", t->thread_id(), t->name());
    if (t == me || !t->is_guest_thread() || !t->thread() || !t->thread_state() || !t->thread_state()->context()) continue;
    const uint32_t start = t->creation_params()->start_address;
    if (np::det::IsWorkerEntry(start)) continue;
    bool dup = false;
    for (const auto& e : s.held) dup = dup || e.thread == t;
    if (dup) continue;
    Held h;
    h.thread = t;
    h.h = static_cast<HANDLE>(t->thread()->native_handle());
    h.tid = t->thread_id();
    h.start = start;
    s.held.push_back(h);
  }
  const auto t0 = std::chrono::steady_clock::now();
  for (;;) {
    bool all = true;
    for (Held& h : s.held) {
      if (h.held || !h.h) continue;
      if (SuspendThread(h.h) == DWORD(-1)) {
        h.h = nullptr;
        continue;
      }
      CONTEXT c = {};
      c.ContextFlags = CONTEXT_CONTROL;
      if (GetThreadContext(h.h, &c) && InSyscall(c.Rip)) {
        h.held = true;
        h.rip = c.Rip;
        h.lr = uint32_t(static_cast<rex::system::XThread*>(const_cast<void*>(h.thread))->thread_state()->context()->lr);
        continue;
      }
      h.rip = c.Rip;
      ResumeThread(h.h);
      all = false;
    }
    if (all || MsSince(t0) > 300.0) break;
    Sleep(1);
  }
  std::string text, running;
  uint32_t n = 0;
  const uint64_t exe = uint64_t(GetModuleHandleW(nullptr));
  for (const Held& h : s.held) {
    if (h.held) {
      ++n;
      text += fmt::format(" {}({:08X}) lr {:08X}", h.tid, h.start, h.lr);
    } else {
      running += fmt::format(" {}({:08X}) rip {}{:X}", h.tid, h.start, h.rip >= exe && h.rip < exe + 0x10000000 ? "exe+" : "",
                             h.rip >= exe && h.rip < exe + 0x10000000 ? h.rip - exe : h.rip);
    }
  }
  Out(fmt::format("other guest threads at the {}: {} held in a system call{}{}{}{}", when, n, n ? ":" : "", text,
                  running.empty() ? "" : "; still running after 300 ms:", running));
  if (!host_listed) {  // once: the SDK's host threads (some run guest code: the audio callbacks, GPU interrupts)
    host_listed = true;
    Out("host threads (not held):" + (host.empty() ? std::string(" none") : host));
  }
}

void ReleaseOthers(Snap& s) {
  for (Held& h : s.held) {
    if (h.held && h.h) ResumeThread(h.h);
    h.held = false;
  }
  FlushDeferred();
}

std::vector<StackSave> GuestStacks(Snap& s, uint8_t* base) {
  std::vector<StackSave> out;
  auto* ks = rex::system::kernel_state();
  if (!ks) return out;
  auto* me = rex::system::XThread::GetCurrentThread();
  for (auto& o : ks->object_table()->GetAllObjects()) {
    if (!o || o->type() != rex::system::XObject::Type::Thread) continue;
    auto* t = static_cast<rex::system::XThread*>(o.get());
    if (!t->is_guest_thread() || !t->pcr_ptr()) continue;
    const bool main = t == me;
    const uint32_t start = t->creation_params()->start_address;
    const Held* held = nullptr;
    for (const Held& h : s.held) held = h.thread == t && h.held ? &h : held;
    if (!main && !held && !np::det::IsWorkerEntry(start)) continue;
    bool dup = false;
    for (const auto& e : out) dup = dup || e.thread == t;
    if (dup) continue;
    auto* pcr = reinterpret_cast<const rex::system::X_KPCR*>(base + t->pcr_ptr());
    StackSave st;
    st.thread = t;
    st.tid = t->thread_id();
    st.start = start;
    st.main = main;
    st.parked = held != nullptr;
    st.high = pcr->stack_base_ptr;
    st.low = pcr->stack_end_ptr;
    if (st.low >= st.high || st.high - st.low > 16u << 20 || st.low < 0x70000000u || st.high > 0x7F000000u) continue;
    if (t->thread_state() && t->thread_state()->context()) {
      st.r1 = uint32_t(t->thread_state()->context()->r1.u64);
      st.lr = uint32_t(t->thread_state()->context()->lr);
    }
    out.push_back(std::move(st));
  }
  return out;
}

void SaveStacks(Snap& s, uint8_t* base) {
  s.stacks = GuestStacks(s, base);
  for (auto& st : s.stacks) {
    st.bytes.assign(base + st.low, base + st.high);
    if (!st.main) {
      auto* c = static_cast<rex::system::XThread*>(const_cast<void*>(st.thread))->thread_state()->context();
      st.ctx.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + sizeof(*c));
    }
  }
}

// At a load: how many words of each saved stack changed since the save; unless DOA4_NP_SNAPTEST_STACKS=leave, the
// stacks go back. The main thread's stack goes back only if its r1 is where it was at the save (the same call
// path into this hook); a worker's only if it still exists.
void LoadStacks(Snap& s, uint8_t* base) {
  const std::vector<StackSave> now = GuestStacks(s, base);
  uint32_t threads = 0, words = 0, put_back = 0;
  std::string text;
  for (const auto& st : s.stacks) {
    const StackSave* cur = nullptr;
    for (const auto& n : now) cur = n.thread == st.thread ? &n : cur;
    if (!cur || cur->low != st.low || cur->high != st.high) {
      text += fmt::format(" tid {} gone", st.tid);
      continue;
    }
    uint32_t changed = 0, first = 0, deepest = 0;
    for (uint32_t o = 0; o + 4 <= st.bytes.size(); o += 4) {
      if (std::memcmp(base + st.low + o, st.bytes.data() + o, 4) == 0) continue;
      if (!changed) first = st.low + o;
      deepest = st.low + o;
      ++changed;
    }
    if (changed) {
      ++threads;
      words += changed;
      if (threads <= 12) {
        text += fmt::format(" tid {}{} ({:08X}) {} words {:08X}-{:08X} r1 {:08X}{}", st.tid, st.main ? " main" : "",
                            st.start, changed, first, deepest, cur->r1,
                            cur->r1 != st.r1 ? fmt::format(" (was {:08X})", st.r1) : std::string());
      }
    }
    if (!s.stacks_fix) continue;
    if (st.main && cur->r1 != st.r1) {
      text += " (main left: r1 moved)";
      continue;
    }
    if (st.parked && (!cur->parked || cur->lr != st.lr)) {
      // held somewhere else than at the save: its host call chain is another one, so its guest state cannot go back
      text += fmt::format(" (tid {} left: {})", st.tid,
                          cur->parked ? fmt::format("lr {:08X}, was {:08X}", cur->lr, st.lr) : std::string("not held"));
      continue;
    }
    std::memcpy(base + st.low, st.bytes.data(), st.bytes.size());
    if (!st.main && !st.ctx.empty() && cur->lr == st.lr) {
      auto* c = static_cast<rex::system::XThread*>(const_cast<void*>(st.thread))->thread_state()->context();
      std::memcpy(reinterpret_cast<uint8_t*>(c), st.ctx.data(), std::min(st.ctx.size(), sizeof(*c)));
    }
    ++put_back;
  }
  Out(fmt::format("thread stacks since the save: {} of {} changed, {} words{}{}{}", threads, s.stacks.size(), words,
                  text.empty() ? "" : ":", text, put_back ? fmt::format("; {} put back", put_back) : std::string()));
}

// Round 29: the main thread runs the game's tasks as fibers (sub_82793F80 switches, the scheduler loop at 82424504),
// each on a stack of its own from MmCreateKernelStack. Those stacks belong to no thread, so the save left them out
// and a load left what the first pass put there: a callee-saved vector register a task restored from its frame came
// back with the first pass's value (401CB094, one boundary), and a 3D sound's channel volume differed (400EAB50).
// A thread's stack allocation starts with a no-access guard page (XThread::AllocateStack); these do not.
std::vector<Snap::FiberStack> FiberStackRanges() {
  std::vector<Snap::FiberStack> out;
  auto* ks = rex::system::kernel_state();
  if (!ks || !ks->memory()) return out;
  rex::memory::BaseHeap* heap = ks->memory()->LookupHeap(0x70000000u);
  if (!heap) return out;
  uint32_t a = 0x70000000u;
  while (a < 0x7F000000u) {
    rex::memory::HeapAllocationInfo info{};
    if (!heap->QueryRegionInfo(a, &info)) break;
    if (!info.state) {
      if (!info.region_size) break;
      a += info.region_size;
      continue;
    }
    const uint32_t lo = info.allocation_base, size = info.allocation_size;
    if (!size || lo + size <= a) break;
    rex::memory::HeapAllocationInfo first{};
    const bool whole = heap->QueryRegionInfo(lo, &first) && (first.state & rex::memory::kMemoryAllocationCommit) &&
                       first.protect == (rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite) &&
                       first.region_size >= size;
    if (whole && size <= (4u << 20) && lo + size <= 0x7F000000u) {
      Snap::FiberStack f;
      f.low = lo;
      f.size = size;
      out.push_back(std::move(f));
    }
    a = lo + size;
  }
  return out;
}

void SaveFiberStacks(Snap& s, uint8_t* base) {
  s.fiber_stacks = FiberStackRanges();
  size_t bytes = 0;
  for (auto& f : s.fiber_stacks) {
    f.bytes.assign(base + f.low, base + f.low + f.size);
    bytes += f.size;
  }
  if (s.tests_done == 0) {
    std::string text;
    for (size_t i = 0; i < s.fiber_stacks.size() && i < 12; ++i)
      text += fmt::format(" {:08X}+{}K", s.fiber_stacks[i].low, s.fiber_stacks[i].size >> 10);
    Out(fmt::format("fiber stacks (no thread owns them) saved with the snapshot: {}, {} KB:{}", s.fiber_stacks.size(),
                    bytes >> 10, text));
  }
}

void LoadFiberStacks(Snap& s, uint8_t* base) {
  if (s.fiber_stacks.empty()) return;
  const std::vector<Snap::FiberStack> now = FiberStackRanges();
  uint32_t changed_stacks = 0, words = 0, put_back = 0, gone = 0;
  std::string text;
  for (const auto& f : s.fiber_stacks) {
    bool there = false;
    for (const auto& n : now) there = there || (n.low == f.low && n.size == f.size);
    if (!there) {
      ++gone;
      continue;
    }
    uint32_t changed = 0, first = 0, last = 0;
    for (uint32_t o = 0; o + 4 <= f.bytes.size(); o += 4) {
      if (std::memcmp(base + f.low + o, f.bytes.data() + o, 4) == 0) continue;
      if (!changed) first = f.low + o;
      last = f.low + o;
      ++changed;
    }
    if (changed) {
      ++changed_stacks;
      words += changed;
      if (changed_stacks <= 8) text += fmt::format(" {:08X} {} words {:08X}-{:08X}", f.low, changed, first, last);
    }
    if (!s.fibers_fix) continue;
    std::memcpy(base + f.low, f.bytes.data(), f.bytes.size());
    ++put_back;
  }
  Out(fmt::format("fiber stacks since the save: {} of {} changed, {} words{}{}{}{}", changed_stacks,
                  s.fiber_stacks.size(), words, text.empty() ? "" : ":", text,
                  gone ? fmt::format("; {} gone", gone) : std::string(),
                  s.fibers_fix ? fmt::format("; {} put back", put_back)
                               : std::string("; left (DOA4_NP_SNAPTEST_FIBERS=leave)")));
}

const char* KTypeName(uint32_t t) {
  using T = rex::system::XObject::Type;
  switch (T(t)) {
    case T::Event: return "event";
    case T::Semaphore: return "semaphore";
    case T::Mutant: return "mutant";
    case T::Thread: return "thread";
    case T::Timer: return "timer";
    case T::File: return "file";
    default: return "other";
  }
}

std::map<uint32_t, KObj> KernelObjects() {
  std::map<uint32_t, KObj> out;
  auto* ks = rex::system::kernel_state();
  if (!ks) return out;
  for (auto& o : ks->object_table()->GetAllObjects()) {
    if (!o) continue;
    KObj k;
    k.ptr = o.get();
    k.type = uint32_t(o->type());
    if (o->type() == rex::system::XObject::Type::Event) {
      uint32_t st = 0;
      static_cast<rex::system::XEvent*>(o.get())->Query(nullptr, &st);
      k.state = int32_t(st);
    }
    for (uint32_t h : o->handles()) out[h] = k;
  }
  return out;
}

// At a load, before the memory goes back: the kernel objects made, gone and (events) set or reset since the save.
// Unless DOA4_NP_SNAPTEST_KOBJ=leave, the events that still exist go back to their state at the save.
void KernelObjectsAtLoad(Snap& s) {
  const std::map<uint32_t, KObj> now = KernelObjects();
  std::map<std::string, uint32_t> made, gone;
  std::string made_text, gone_text, changed_text;
  uint32_t changed = 0, put_back = 0;
  for (const auto& [h, k] : now) {
    auto it = s.kobj_save.find(h);
    if (it == s.kobj_save.end() || it->second.ptr != k.ptr) {
      if (++made[KTypeName(k.type)] <= 6) made_text += fmt::format(" {} {:08X}", KTypeName(k.type), h);
      continue;
    }
    if (k.type == uint32_t(rex::system::XObject::Type::Event) && it->second.state >= 0 && it->second.state != k.state) {
      if (++changed <= 16) changed_text += fmt::format(" {:08X} {}->{}", h, it->second.state, k.state);
      if (s.kobj_fix) {
        auto* ev = static_cast<rex::system::XEvent*>(const_cast<void*>(k.ptr));
        if (it->second.state) ev->Set(0, false);
        else ev->Reset();
        ++put_back;
      }
    }
  }
  for (const auto& [h, k] : s.kobj_save) {
    auto it = now.find(h);
    if (it == now.end() || it->second.ptr != k.ptr) {
      if (++gone[KTypeName(k.type)] <= 6) gone_text += fmt::format(" {} {:08X}", KTypeName(k.type), h);
    }
  }
  auto counts = [](const std::map<std::string, uint32_t>& m) {
    std::string t;
    for (const auto& [n, c] : m) t += fmt::format("{}{} {}", t.empty() ? "" : ", ", c, n);
    return t.empty() ? std::string("none") : t;
  };
  Out(fmt::format("kernel objects since the save: made {}{}{}; gone {}{}{}; {} events set or reset{}{}{}",
                  counts(made), made_text.empty() ? "" : " (e.g.", made_text.empty() ? "" : made_text + ")",
                  counts(gone), gone_text.empty() ? "" : " (e.g.", gone_text.empty() ? "" : gone_text + ")", changed,
                  changed ? ":" : "", changed_text,
                  put_back ? fmt::format(" ({} put back to the save)", put_back) : std::string()));
}

// After the memory went back: guest dispatcher headers in the restored pages whose stash names a host object that is
// gone, or whose handle now belongs to another object, would make the game wait on (or crash in) the wrong object.
// Unless DOA4_NP_SNAPTEST_KOBJ=leave, such a stash is cleared, so the next use makes a new host object from the
// header's restored state (as at the header's first use).
void RepairStashes(Snap& s, uint8_t* base) {
  if (!rex::system::kernel_state()) return;
  const std::map<uint32_t, KObj> now = KernelObjects();
  uint32_t stashes = 0, stale = 0;
  std::string text;
  for (const Chunk& c : s.chunks) {
    for (uint32_t o = 0; o + 16 <= c.len; o += 4) {
      const uint32_t a = c.addr + o;
      if (Kept(s, a + 8)) continue;
      auto* h = reinterpret_cast<rex::system::X_DISPATCH_HEADER*>(base + a);
      if (h->wait_list_flink != rex::system::kXObjSignature) continue;
      ++stashes;
      const uint32_t handle = h->wait_list_blink;
      auto saved = s.kobj_save.find(handle);
      auto obj = now.find(handle);
      const bool ok = obj != now.end() && saved != s.kobj_save.end() && saved->second.ptr == obj->second.ptr;
      if (ok) continue;
      if (++stale <= 12) {
        text += fmt::format(" {:08X}->{:08X}{}", a, handle,
                            obj == now.end() ? " (gone)" : saved == s.kobj_save.end() ? " (made since)" : " (another object)");
      }
      if (s.kobj_fix) {
        h->wait_list_flink = 0;
        h->wait_list_blink = 0;
      }
    }
  }
  Out(fmt::format("{} kernel-object stashes in the restored memory, {} naming an object made or gone since the save{}{}{}",
                  stashes, stale, stale ? ":" : "", text,
                  stale && s.kobj_fix ? " (cleared)" : ""));
}

void SaveHeaps(Snap& s);
void LoadHeaps(Snap& s);
void TakeHeaps(std::vector<Snap::HeapTable>* out);
void CompareHeaps(const Snap& s);

size_t CaptureByHeaps(uint8_t* base, const unsigned char* map, std::vector<Chunk>* chunks, std::vector<uint8_t>* buf);
std::string HeapEntryText(uint32_t a);
bool HeapWritable(uint32_t a);
uint32_t DeltaSave(Snap& s, uint8_t* base, double* ms);
std::string SavedEntryText(const Snap& s, uint32_t a);
extern uint32_t g_heap_pages, g_asked_pages, g_asked_runs;

bool SameHeaps(const std::vector<Snap::HeapTable>& a, const std::vector<Snap::HeapTable>& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].addr != b[i].addr || a[i].unreserved != b[i].unreserved || a[i].table != b[i].table) return false;
  }
  return true;
}

// Round 26: a guest thread that is neither the main thread nor held nor a worker whose stack and registers go back
// (the sound thread, tid 2) keeps running across the load. Its PCR (current IRQL, ...) and its thread object are
// its own live state: putting back the copy of the save gave it the IRQL it had then (DISPATCH, inside a spin lock),
// so the sound code then ran as if raised and started no new voice. They are left as they are now.
void FindRunningThreads(Snap& s, uint8_t* base) {
  s.thread_keeps.clear();
  auto* ks = rex::system::kernel_state();
  if (!ks || !s.threads_fix) return;
  const std::vector<StackSave> rewound = GuestStacks(s, base);
  auto* me = rex::system::XThread::GetCurrentThread();
  std::string text;
  int n = 0;
  for (auto& o : ks->object_table()->GetAllObjects()) {
    if (!o || o->type() != rex::system::XObject::Type::Thread) continue;
    auto* t = static_cast<rex::system::XThread*>(o.get());
    // round 26: host threads too (tid 2, the audio thread, runs the game's sound callback with its own PCR)
    if (!t->pcr_ptr() || t == me) continue;
    bool back = false;
    for (const auto& st : rewound) back = back || st.thread == t;
    if (back) continue;
    s.thread_keeps.push_back(Keep{t->pcr_ptr(), t->pcr_ptr() + 0x2D8});
    if (t->guest_object()) s.thread_keeps.push_back(Keep{t->guest_object(), t->guest_object() + 0xAB0});
    if (++n <= 12) {
      text += t->is_guest_thread() ? fmt::format(" {}({:08X})", t->thread_id(), t->creation_params()->start_address)
                                   : fmt::format(" {}(host)", t->thread_id());
    }
  }
  if (!s.tests_done) Out(fmt::format("threads left running (their PCR and thread object stay live): {}{}", n,
                                     n ? ":" + text : std::string()));
}

void Save(Snap& s, uint8_t* base, uint32_t frame, uint8_t fight_state) {
  FindDevice(s, base);
  const double gpu_ms = s.fence_rewind ? WaitGpu(s, base, 100) : 0;
  // 0.3.135: where a save's time goes (the harness's 57 ms is not what a rollback's save has to cost)
  std::string tm;
  auto lap = std::chrono::steady_clock::now();
  double lean_ms = 0;  // 0.3.152: the save without what only the harness needs (its hash)
  const auto Lap = [&](const char* what) {
    const double ms = MsSince(lap);
    tm += fmt::format("{}{} {:.2f}", tm.empty() ? "" : ", ", what, ms);
    if (std::strcmp(what, "hash") != 0) lean_ms += ms;
    lap = std::chrono::steady_clock::now();
  };
  HoldOthers(s, "save");
  Lap("hold the other threads");
  const auto t0 = std::chrono::steady_clock::now();
  AddLive(&s.live, s.live_new);
  s.live_new.clear();
  FindRunningThreads(s, base);
  BuildKeeps(s);
  Lap("running threads and keeps");
  uint32_t pages = 0;
  if (s.full) {
    // every committed, writable page of the areas (at most 768 MB), whether the game's code wrote it or not
    std::memset(s.saved, 0, sizeof s.saved);
    uint64_t total = 0;
    for (const auto& [lo, hi] : {std::pair<uint32_t, uint32_t>{0x00010000u, 0x70000000u},
                                 std::pair<uint32_t, uint32_t>{0x80000000u, 0xA0000000u}}) {
      ForCommitted(base, lo, hi - lo, [&](uint32_t a, uint32_t n) {
        for (uint32_t p = a >> kPageShift; p < (a + n) >> kPageShift; ++p) {
          if (!SnapPage(p, 0, 0) || total >= (768ull << 20)) continue;
          s.saved[p] = 1;
          total += kPage;
          ++pages;
        }
      });
    }
    if (total >= (768ull << 20)) Out("the full snapshot reached 768 MB: the rest of the committed memory is left out");
  } else {
    for (uint32_t p = 0; p < kPages; ++p) {
      s.saved[p] = s.seen[p] && SnapPage(p, 0, 0);
      pages += s.saved[p];
    }
    if (s.base_image && !s.base_taken) {
      s.base_taken = true;
      const auto bt0 = std::chrono::steady_clock::now();
      std::vector<unsigned char> bmap(kPages, 0);
      for (uint32_t p = 0; p < kPages; ++p) bmap[p] = !s.seen[p] && SnapPage(p, 0, 0);
      const size_t bb = CaptureByHeaps(base, bmap.data(), &s.base_chunks, &s.base_buf);
      if (bb > (1024ull << 20)) {
        Out(fmt::format("base image: {:.0f} MB is more than 1 GB: not kept", bb / 1048576.0));
        s.base_chunks.clear();
        std::vector<uint8_t>().swap(s.base_buf);
      }
      Out(fmt::format("base image: {:.1f} MB of committed, writable pages not yet written, in {} runs, {:.1f} ms "
                      "(once; a load puts back from it any page the first pass wrote first)",
                      bb / 1048576.0, s.base_chunks.size(), MsSince(bt0)));
    }
    if (s.xex_all) {
      s.xex_pages = 0;
      for (uint32_t p = 0x80000000u >> kPageShift; p < (0x90000000u >> kPageShift); ++p) {
        if (s.saved[p] || !SnapPage(p, 0, 0) || !HeapWritable(p << kPageShift)) continue;
        s.saved[p] = 1;
        ++pages;
        ++s.xex_pages;
      }
    }
  }
  Lap("page list");
  // 0.3.143: the committed runs of the marked pages, kept while the marks and the heaps' page tables stay the same
  bool list_hit = false;
  std::vector<Snap::HeapTable> heaps_now;
  if (s.pagelist_cache) {
    TakeHeaps(&heaps_now);
    list_hit = s.pagelist.valid && SameHeaps(s.pagelist.heaps, heaps_now) &&
               std::memcmp(s.pagelist.map.data(), s.saved, sizeof s.saved) == 0;
  }
  Lap(list_hit ? "heap tables (page list kept)" : "heap tables (page list made)");
  size_t bytes = 0;
  if (list_hit) {
    ++s.pagelist_hits;
    s.chunks = s.pagelist.chunks;
    bytes = s.pagelist.bytes;
    if (s.buf.size() < bytes) s.buf.resize(bytes);
    for (const Chunk& c : s.chunks) std::memcpy(s.buf.data() + c.off, base + c.addr + HostOff(c.addr), c.len);
  } else {
    ++s.pagelist_misses;
    if (s.pagelist_cache && s.pagelist.valid) {
      const bool marks = std::memcmp(s.pagelist.map.data(), s.saved, sizeof s.saved) != 0;
      const bool heaps = !SameHeaps(s.pagelist.heaps, heaps_now);
      s.pagelist_new_marks += marks;
      s.pagelist_new_heaps += heaps;
    }
    // 0.3.144: round 46 kept the list at only 1 of 30 saves (the marks or the heaps change between saves 61 frames
    // apart), so it is made from the SDK's heap page tables (committed and writable pages) instead of VirtualQuery
    bytes = s.pagelist_cache ? CaptureByHeaps(base, s.saved, &s.chunks, &s.buf) : Capture(base, s.saved, &s.chunks, &s.buf);
    if (s.pagelist_cache) {
      s.pagelist.map.assign(s.saved, s.saved + sizeof s.saved);
      s.pagelist.heaps = std::move(heaps_now);
      s.pagelist.chunks = s.chunks;
      s.pagelist.bytes = bytes;
      s.pagelist.valid = true;
    }
  }
  Lap("copy");
  // 0.3.152: the split of the snapshot's list, before the physical capture uses the same counters
  const uint32_t list_heap_pages = g_heap_pages, list_asked_pages = g_asked_pages, list_asked_runs = g_asked_runs;
  // physical memory the game's code wrote: not in the snapshot (the GPU reads and writes it), copied to report
  std::memset(s.phys_map, 0, sizeof s.phys_map);
  // 0xA0000000-0xFFFFFFFF: round 19 found the 0xE0000000 heap left out (0.3.122 and before)
  for (uint32_t p = 0xA0000000u >> kPageShift; p < kPages; ++p) s.phys_map[p] = s.seen[p];
  if (s.phys_max_run) {
    s.phys_runs_left = 0;
    s.phys_bytes_left = 0;
    for (const Range& r : Runs(s.phys_map, kPages)) {
      if (uint64_t(r.pages) << kPageShift <= s.phys_max_run) continue;
      ++s.phys_runs_left;
      s.phys_bytes_left += uint64_t(r.pages) << kPageShift;
      std::memset(s.phys_map + r.first_page, 0, r.pages);
    }
  }
  // 0.3.152: from the heap tables too (round 57: the physical copy still took ~5 ms for 1.5 MB, asking Windows)
  const size_t phys_bytes = s.pagelist_cache ? CaptureByHeaps(base, s.phys_map, &s.phys_chunks, &s.phys_buf)
                                             : Capture(base, s.phys_map, &s.phys_chunks, &s.phys_buf);
  Out(fmt::format("physical memory the game's code wrote: {:.1f} MB in {} chunks copied for the load's report{}{}",
                  double(phys_bytes) / (1024.0 * 1024.0), s.phys_chunks.size(),
                  s.phys_restore ? " (and put back: DOA4_NP_SNAPTEST_PHYS=restore)" : "",
                  s.phys_max_run ? fmt::format("; {} runs longer than {} KB ({:.1f} MB) left out", s.phys_runs_left,
                                               s.phys_max_run / 1024, s.phys_bytes_left / 1048576.0)
                                 : std::string()));
  const double copy_ms = MsSince(t0);
  Lap("physical copy");
  std::string bench;
  {
    // the same bytes again into a buffer that is already there, compared with it, and copied out of it: what the
    // copy, a search for changed pages and a restore cost without the list building and without new memory
    static std::vector<uint8_t> b1, b2;
    if (b1.size() < bytes) b1.resize(bytes);
    if (b2.size() < bytes) b2.resize(bytes);
    auto bt = std::chrono::steady_clock::now();
    for (const Chunk& c : s.chunks) std::memcpy(b1.data() + c.off, base + c.addr + HostOff(c.addr), c.len);
    const double cold = MsSince(bt);
    bt = std::chrono::steady_clock::now();
    for (const Chunk& c : s.chunks) std::memcpy(b1.data() + c.off, base + c.addr + HostOff(c.addr), c.len);
    const double warm = MsSince(bt);
    bt = std::chrono::steady_clock::now();
    size_t diff_pages = 0;
    for (const Chunk& c : s.chunks) {
      for (uint32_t o = 0; o < c.len; o += kPage) {
        diff_pages += std::memcmp(b1.data() + c.off + o, base + c.addr + HostOff(c.addr) + o, std::min<uint32_t>(kPage, c.len - o)) != 0;
      }
    }
    const double cmp = MsSince(bt);
    bt = std::chrono::steady_clock::now();
    std::memcpy(b2.data(), b1.data(), bytes);
    const double back = MsSince(bt);
    bt = std::chrono::steady_clock::now();
    size_t n_chunks = 0;
    std::vector<std::pair<uint32_t, uint32_t>> fresh;
    for (const Range& r : Runs(s.saved, kPages)) {
      ForCommitted(base, r.first_page << kPageShift, r.pages << kPageShift, [&](uint32_t a, uint32_t n) {
        ++n_chunks;
        fresh.emplace_back(a, n);
      });
    }
    const double list = MsSince(bt);
    // 0.3.143: the list the save used (kept or made) against one made now
    // compared as the bytes they cover: adjacent runs are joined first (Windows splits a run where its regions do)
    const auto Join = [](std::vector<std::pair<uint32_t, uint32_t>> v) {
      std::vector<std::pair<uint32_t, uint32_t>> o;
      for (const auto& r : v) {
        if (!o.empty() && uint64_t(o.back().first) + o.back().second == r.first) o.back().second += r.second;
        else o.push_back(r);
      }
      return o;
    };
    fresh = Join(std::move(fresh));
    std::vector<std::pair<uint32_t, uint32_t>> used_runs;
    for (const Chunk& c : s.chunks) used_runs.emplace_back(c.addr, c.len);
    used_runs = Join(std::move(used_runs));
    bool same = fresh == used_runs;
    if (!same) {
      ++s.pagelist_bad;
      s.pagelist.valid = false;  // made again at the next save
    }
    std::string first_diff;
    if (!same) {
      size_t i = 0;
      while (i < fresh.size() && i < used_runs.size() && fresh[i] == used_runs[i]) ++i;
      first_diff = fmt::format(" - FIRST DIFFERENCE at run {}: used {} now {}", i,
                               i < used_runs.size() ? fmt::format("{:08X}+{:X}", used_runs[i].first, used_runs[i].second) : "none",
                               i < fresh.size() ? fmt::format("{:08X}+{:X}", fresh[i].first, fresh[i].second) : "none");
      // 0.3.145: the first page the two lists disagree on, and what the SDK's table says about it
      if (i < fresh.size() && i < used_runs.size()) {
        const auto& u = used_runs[i];
        const auto& f = fresh[i];
        const uint32_t at = u.first == f.first ? u.first + std::min(u.second, f.second) : std::min(u.first, f.first);
        first_diff += fmt::format("; page {:08X}: {}", at, HeapEntryText(at));
      }
    }
    bench = fmt::format("copy {:.2f} then {:.2f}, compare by page {:.2f} ({} pages differ), buffer to buffer {:.2f}, "
                        "list of {} committed runs {:.2f}; page list {} ({} kept, {} made so far; {} pages from the heap tables, {} asked of Windows in {} runs), {}{}",
                        cold, warm, cmp, diff_pages, back, n_chunks, list, list_hit ? "kept" : "made",
                        s.pagelist_hits, s.pagelist_misses, list_heap_pages, list_asked_pages, list_asked_runs,
                        same ? "the same as a fresh one" : "DIFFERS from a fresh one", first_diff);
    lap = std::chrono::steady_clock::now();
  }
  // memory that changes while the game stands at the boundary: written by the GPU or by threads that run on (kept)
  Sleep(kSettleMs);
  const std::vector<uint32_t> moved = ChangedWords(s, base, s.chunks, s.buf, true);
  if (!moved.empty()) {
    AddLive(&s.live, moved);
    BuildKeeps(s);
    Out(fmt::format("{} words changed by themselves in {} ms at the save (kept from now on): {}", moved.size(),
                    kSettleMs, WordsText(base, moved, s.chunks, s.buf, 16)));
  }
  lap = std::chrono::steady_clock::now();
  if (s.dev) s.dev_save.assign(base + s.dev, base + s.dev_end);
  const Fence fence = ReadFence(s, base);
  s.fence_at_save = fence.issued;
  const uint32_t clocks = np::det::SaveClocks();
  np::det::SaveAudio();
  Lap("device, clocks, audio");
  s.xma_saved = s.xma_rewind && SaveXma(base);
  Lap("XMA");
  s.kobj_save = KernelObjects();
  Lap("kernel objects");
  SaveStacks(s, base);
  s.wstacks.clear();
  for (const auto& st : s.stacks) {
    if (st.start == 0x82370638) s.wstacks.emplace_back(st.low, st.high);
  }
  static bool told = false;
  if (!told) {
    told = true;
    std::string t;
    for (const auto& r : s.wstacks) t += fmt::format(" {:08X}-{:08X}", r.first, r.second);
    Out(fmt::format("cloth worker stacks (82370638): {}{}; an address into one is compared as its offset from the top{}",
                    s.wstacks.size(), t, s.mask_wstacks ? std::string() : std::string(" - off (DOA4_NP_SNAPTEST_WSTACKS=hash)")));
  }
  Lap("thread stacks");
  SaveFiberStacks(s, base);
  Lap("fiber stacks");
  std::memset(s.test, 0, sizeof s.test);
  s.fib_save = Fibers();
  if (s.fibers_fix) {
    uint32_t fo[4] = {};
    doa4_fibers_save(fo);
    if (!s.host_fibers_said) {
      s.host_fibers_said = true;
      Out(fmt::format("host fibers saved with the snapshot: {} fibers, {} parked with a host stack copy ({} KB), {} "
                      "running", fo[0], fo[1], fo[2] / 1024, fo[3]));
    }
  }
  Lap("host fibers");
  s.h1.assign(1, Hash(s, base));
  Lap("hash");
  s.h2.clear();
  s.inputs.clear();
  Census c = Count(s.saved, kPages);
  std::string areas;
  for (size_t a = 0; a < size_t(Area::kCount); ++a) {
    if (c.by_area[a]) areas += fmt::format("{}{} {} KB", areas.empty() ? "" : ", ", AreaName(Area(a)), c.by_area[a] * 4u);
  }
  Out(fmt::format("test {} of {}: saved the state entering frame {} (fight state {}): {} pages, {:.1f} MB in {} chunks, "
                  "{:.1f} ms ({}); {} kept words; {} thread clocks saved; fence {:08X}, the GPU finished {:08X} "
                  "(at {:08X}){}",
                  s.tests_done + 1, s.cfg.count, frame, fight_state, pages, double(bytes) / (1024.0 * 1024.0),
                  s.chunks.size(), copy_ms, areas, s.live.size(), clocks, fence.issued, fence.finished, fence.wb_addr,
                  !s.fence_rewind  ? std::string()
                  : gpu_ms < 0     ? std::string("; the GPU was still busy after 100 ms")
                                   : fmt::format("; waited {:.1f} ms for the GPU", gpu_ms)));
  lap = std::chrono::steady_clock::now();
  // 0.3.152: the tables taken for the page list are the ones to keep (the other threads are held since)
  if (s.pagelist_cache && s.pagelist.valid) {
    s.heaps = s.pagelist.heaps;
  } else {
    SaveHeaps(s);
  }
  Lap("heap page tables");
  ReleaseOthers(s);
  Lap("release the threads");
  Out(fmt::format("save timing (ms): {}; without the harness hash {:.2f}", tm, lean_ms));
  Out("save bench (ms): " + bench);
  if (s.tests_done + 1 == g_watch_test) WatchArm(1, base);
}

void EndFirstPass(Snap& s, uint8_t* base) {
  TakeHeaps(&s.heaps_end);
  // the pages the first pass wrote outside the snapshot (in the areas it covers): the snapshot cannot put them back
  CaptureTestPages(s, base, &s.end_chunks, &s.end_buf, &s.outside);
  if (s.outside) {
    std::vector<unsigned char> outside(kPages, 0);
    for (uint32_t p = 0; p < kPages; ++p) outside[p] = s.test[p] && !s.saved[p] && SnapPage(p, 0, 0);
    std::string runs;
    for (const Range& x : Ranges(outside.data(), kPages, 12)) runs += (runs.empty() ? "" : ", ") + RangeText(x);
    Out(fmt::format("{} pages were first written during the first pass (not in the snapshot; put back from the base image unless DOA4_NP_SNAPTEST_BASE=off): {}",
                    s.outside, runs));
    uint32_t shown = 0;
    for (uint32_t p = 0; p < kPages && shown < 4; ++p) {
      if (!outside[p]) continue;
      ++shown;
      Out(fmt::format("  page {:08X}: at the save {}; now {}", p << kPageShift, SavedEntryText(s, p << kPageShift),
                      HeapEntryText(p << kPageShift)));
    }
  }
}

void Load(Snap& s, uint8_t* base) {
  if (s.tests_done + 1 == g_watch_test) WatchArm(2, base);
  std::string tm;
  auto lap = std::chrono::steady_clock::now();
  const auto Lap = [&](const char* what) {
    tm += fmt::format("{}{} {:.2f}", tm.empty() ? "" : ", ", what, MsSince(lap));
    lap = std::chrono::steady_clock::now();
  };
  HoldOthers(s, "load");
  Lap("hold the other threads");
  LoadHeaps(s);
  Lap("heap page tables");
  // the fibers: a fiber parked somewhere else than at the save resumes its host stack where it is now, with the
  // guest state of the save (rb_snap.h)
  s.fib_end1 = Fibers();
  uint32_t moved_fibers = 0;
  Out("fibers at the load against the save: " + FiberText(s.fib_save, s.fib_end1, &moved_fibers));
  if (s.fibers_fix) {
    uint32_t fo[5] = {};
    doa4_fibers_load(fo);
    Out(fmt::format("host fibers since the save: {} parked again (their host stacks go back when they next run), {} "
                    "re-made (the old one is back), {} made since (removed), {} cannot go back, {} gone",
                    fo[0], fo[1], fo[2], fo[3], fo[4]));
  }
  if (s.full) {
    // pages that changed since the save although the game's code did not write them (file reads, sound, the GPU)
    const std::vector<uint32_t> words = ChangedWords(s, base, s.chunks, s.buf, true);
    std::vector<uint32_t> unmarked;
    for (uint32_t w : words) {
      if (!s.test[w >> kPageShift]) unmarked.push_back(w);
    }
    Out(fmt::format("{} words in pages the game's code did not write changed since the save{}{}", unmarked.size(),
                    unmarked.empty() ? "" : ": ", PagesText(unmarked, 16)));
  }
  // the device words the first pass changed (they keep their new values)
  if (s.dev && s.dev_save.size() == s.dev_end - s.dev) {
    std::string t;
    uint32_t n = 0, top = 0;
    for (uint32_t o = 0; o + 4 <= kDeviceSize; o += 4) {
      const uint32_t was = Be32(s.dev_save.data() + o), now = Be32(base + s.dev + o);
      if (was == now) continue;
      top = o;
      if (++n <= (s.dev_listed ? 48u : 100000u)) t += fmt::format("{}+{} {:08X}->{:08X}", n > 1 ? ", " : "", o, was, now);
    }
    s.dev_listed = true;
    Out(fmt::format("{} device words changed since the save (highest at +{}){}{}", n, top, n ? ": " : "", t));
  }
  const double gpu_ms = s.fence_rewind ? WaitGpu(s, base, 100) : 0;
  ClassifyDeviceLive(s, base);
  if (s.dev_restore && s.dev_state_only) {
    std::string t;
    for (size_t i = 0; i < s.dev_refs.size() && i < 16; ++i) {
      const uint32_t o = s.dev_refs[i];
      t += fmt::format(" +{} {:08X}->{:08X}", o, Be32(base + s.dev + o), Be32(s.dev_save.data() + o));
    }
    Out(fmt::format("device references on bound objects since the save (beyond the render state; put back): {}:{}{}",
                    s.dev_refs.size(), t, s.dev_refs.size() > 16 ? " ..." : ""));
  }
  if (s.dev_restore && !s.dev_state_only) {
    Out(fmt::format("device words left as they are (they moved with the ring, or DOA4_NP_SNAPTEST_DEVLIVE): {}:{}",
                    s.dev_live.size(), DevLiveText(s, base)));
  }
  {
    // the physical pages the game's code wrote: how many words changed since the save, by page run
    std::vector<uint32_t> changed;
    for (const Chunk& c : s.phys_chunks) {
      for (uint32_t o = 0; o + 4 <= c.len; o += 4) {
        if (std::memcmp(base + c.addr + HostOff(c.addr) + o, s.phys_buf.data() + c.off + o, 4) != 0) changed.push_back(c.addr + o);
      }
    }
    Out(fmt::format("physical memory since the save: {} words changed{}{}", changed.size(), changed.empty() ? "" : ": ",
                    PagesText(changed, 24)));
  }
  KernelObjectsAtLoad(s);
  // Round 21: the GPU command stream is game-written physical memory, but it must not go back. The device's word +0 is
  // its command write pointer; what the game wrote between the save's and the load's pointer (and the commands it has
  // written but not yet handed to the GPU, just behind the load's) stays as it is. Putting it back made the GPU run old
  // bytes in the replay's first submission ("INDIRECT RINGBUFFER: Failed to execute packet") and the game wait on a
  // fence for ever (the 4096 run's freeze).
  std::vector<std::pair<uint64_t, uint64_t>> cmd_spans;
  uint32_t cmd_save = 0, cmd_now = 0;
  if (s.dev && s.dev_save.size() >= 4) {
    cmd_save = Be32(s.dev_save.data());
    cmd_now = Be32(base + s.dev);
    constexpr uint64_t kPad = 64u << 10, kSpan = 16u << 20;
    if (cmd_save >= 0xA0000000u && cmd_now >= 0xA0000000u) {
      if (cmd_now >= cmd_save && cmd_now - cmd_save < (64u << 20)) {
        cmd_spans.push_back({uint64_t(cmd_save) - kPad, uint64_t(cmd_now) + kPad});
      } else {  // the ring wrapped: from the save's pointer to the ring's end, from its start to the load's
        cmd_spans.push_back({uint64_t(cmd_save) - kPad, uint64_t(cmd_save) + kSpan});
        cmd_spans.push_back({uint64_t(cmd_now) - kSpan, uint64_t(cmd_now) + kPad});
      }
    }
  }
  // 0.3.153: the first pass's per-frame saves, and the pages that differ from the save against the marks
  FoldMarks(s);  // what the other threads wrote since the boundary (they are held now)
  {
    std::string t;
    for (const auto& d : s.delta_test) t += fmt::format("{}{} pages ({:.1f} MB) {:.2f} ms", t.empty() ? "" : ", ", d.first, d.first * double(kPage) / 1048576.0, d.second);
    Out("per-frame saves of the pages written since the frame before: " + t);
    uint32_t changed = 0, unmarked = 0, kept = 0;
    std::vector<uint32_t> first;
    for (const Chunk& c : s.chunks) {
      for (uint32_t o = 0; o < c.len; o += kPage) {
        const uint32_t a = c.addr + o;
        if (std::memcmp(base + a + HostOff(a), s.buf.data() + c.off + o, kPage) == 0) continue;
        ++changed;
        if (s.test[a >> kPageShift]) continue;
        if (s.keep_page[a >> kPageShift]) {
          ++kept;
          continue;
        }
        ++unmarked;
        if (first.size() < 12) first.push_back(a);
      }
    }
    s.changed_pages += changed;
    s.unmarked_pages += unmarked;
    ++s.loads;
    std::string ft;
    for (uint32_t a : first) ft += fmt::format(" {:08X}", a);
    Out(fmt::format("{} pages differ from the save; {} of them not marked as written by the game's code ({} more hold "
                    "kept ranges){}{}", changed, unmarked, kept, first.empty() ? "" : ":", ft));
  }
  const auto t0 = std::chrono::steady_clock::now();
  lap = t0;
  const Fence fence_before = ReadFence(s, base);  // the device's counter before the restore (restore mode puts it back)
  // the kept bytes as they are now
  std::vector<uint8_t> kept;
  for (const Keep& k : s.live_keeps) kept.insert(kept.end(), base + k.lo, base + k.hi);
  size_t restored = 0, skipped = 0;
  // 0.3.143: when the heaps' page tables are as they were at the save, the saved runs are all still committed and
  // writable, so they are copied back without asking Windows again for each one
  bool direct = false;
  if (s.pagelist_cache && s.pagelist.valid) {
    std::vector<Snap::HeapTable> heaps_now;
    TakeHeaps(&heaps_now);
    direct = SameHeaps(s.pagelist.heaps, heaps_now);
  }
  const bool by_marks = direct && s.delta_restore;
  for (const Chunk& c : s.chunks) {
    if (by_marks) {  // 0.3.153: only the pages marked since the save, in runs
      uint32_t o = 0;
      while (o < c.len) {
        if (!s.test[(c.addr + o) >> kPageShift]) {
          o += kPage;
          continue;
        }
        uint32_t e = o + kPage;
        while (e < c.len && s.test[(c.addr + e) >> kPageShift]) e += kPage;
        std::memcpy(base + c.addr + o, s.buf.data() + c.off + o, e - o);
        restored += e - o;
        s.delta_restored_pages += (e - o) >> kPageShift;
        o = e;
      }
      continue;
    }
    if (direct) {
      std::memcpy(base + c.addr, s.buf.data() + c.off, c.len);
      restored += c.len;
      continue;
    }
    size_t done = 0;
    ForCommitted(base, c.addr, c.len, [&](uint32_t a, uint32_t n) {
      std::memcpy(base + a, s.buf.data() + c.off + (a - c.addr), n);
      done += n;
    });
    restored += done;
    skipped += c.len - done;
  }
  Lap(by_marks ? "copy back (pages marked since the save)" : direct ? "copy back (runs as saved)" : "copy back");
  // 0.3.147: the pages the first pass wrote first, from the base image (see Snap::base_image)
  if (s.base_image && s.base_taken) {
    uint32_t put = 0, missing = 0;
    for (uint32_t p = 0; p < kPages; ++p) {
      if (!s.test[p] || s.saved[p] || !SnapPage(p, 0, 0)) continue;
      const uint32_t a = p << kPageShift;
      auto it = std::upper_bound(s.base_chunks.begin(), s.base_chunks.end(), a,
                                 [](uint32_t x, const Chunk& c) { return x < c.addr; });
      if (it == s.base_chunks.begin() || a >= std::prev(it)->addr + std::prev(it)->len) {
        ++missing;
        continue;
      }
      const Chunk& c = *std::prev(it);
      std::memcpy(base + a + HostOff(a), s.base_buf.data() + c.off + (a - c.addr), kPage);
      ++put;
    }
    s.base_restored += put;
    s.base_missing += missing;
    if (put || missing) {
      Out(fmt::format("base image: {} pages the first pass wrote first put back{}", put,
                      missing ? fmt::format(", {} it did not hold", missing) : ""));
    }
  }
  Lap("first-written pages");
  size_t off = 0;
  for (const Keep& k : s.live_keeps) {
    std::memcpy(base + k.lo, kept.data() + off, k.hi - k.lo);
    off += k.hi - k.lo;
  }
  if (s.dev_restore && s.dev_save.size() == kDeviceSize) {
    // the device goes back to the save, except the words that follow the ring
    std::vector<uint32_t> live_now;
    for (uint32_t o : s.dev_live) live_now.push_back(Be32(base + s.dev + o));
    std::memcpy(base + s.dev, s.dev_save.data(), kDeviceSize);
    for (size_t k = 0; k < s.dev_live.size(); ++k) Put32(base + s.dev + s.dev_live[k], live_now[k]);
  }
  std::string fence_text;
  if (s.fence_rewind && s.dev) {
    const Fence f = fence_before;
    Put32(base + s.dev + kFenceCounter, s.fence_at_save);
    if (f.wb_addr) Put32(GuestPtr(base, f.wb_addr), s.fence_at_save - 2);
    fence_text = fmt::format("; fence {:08X} (GPU finished {:08X}{}) put back to {:08X}", f.issued, f.finished,
                             gpu_ms < 0 ? ", still busy after 100 ms" : fmt::format(" after {:.1f} ms", gpu_ms),
                             s.fence_at_save);
  }
  Lap("keeps, device, fence");
  size_t cmd_skipped = 0;
  if (s.phys_restore) {
    for (const Chunk& c : s.phys_chunks) {
      // the chunk minus the command stream's spans, piece by piece
      uint64_t a = c.addr;
      const uint64_t end = uint64_t(c.addr) + c.len;
      while (a < end) {
        uint64_t b = end;
        bool skip = false;
        for (const auto& sp : cmd_spans) {
          if (a >= sp.first && a < sp.second) {
            skip = true;
            b = std::min(b, sp.second);
          } else if (sp.first > a) {
            b = std::min(b, sp.first);
          }
        }
        const uint32_t n = uint32_t(b - a);
        if (skip) {
          cmd_skipped += n;
        } else {
          std::memcpy(base + a + HostOff(a), s.phys_buf.data() + c.off + (a - c.addr), n);
        }
        a = b;
      }
    }
  }
  const uint32_t clocks = np::det::RestoreClocks();
  const int64_t audio_back = s.audio_rewind ? np::det::RestoreAudio() : -2;
  const int xma_back = s.xma_saved ? RestoreXma(base) : -2;
  const double ms = MsSince(t0);
  Lap("physical, registers, clocks, XMA and the rest");
  RepairStashes(s, base);
  Lap("stashes");
  LoadStacks(s, base);
  LoadFiberStacks(s, base);
  Lap("stacks");
  Out("load timing (ms): " + tm);
  Sleep(kSettleMs);
  const std::vector<uint32_t> moved = ChangedWords(s, base, s.chunks, s.buf, true);
  if (s.phys_restore) {
    Out(fmt::format("GPU command stream (device +0) {:08X} at the save, {:08X} now: {} KB of it left out of the physical "
                    "restore",
                    cmd_save, cmd_now, cmd_skipped / 1024));
  }
  Out(fmt::format("restored the state of frame {} ({:.1f} MB, {} kept ranges, {} thread clocks) in {:.1f} ms{}{}{}",
                  s.at, double(restored) / (1024.0 * 1024.0), s.keeps.size(), clocks, ms, fence_text,
                  skipped ? fmt::format("; {} KB no longer committed, not restored", skipped / 1024) : "",
                  moved.empty() ? std::string()
                                : fmt::format("; {} words changed by themselves in {} ms after it (kept from the next "
                                              "test on): {}",
                                              moved.size(), kSettleMs, WordsText(base, moved, s.chunks, s.buf, 16))));
  AddLive(&s.live_new, moved);
  Out(audio_back >= 0   ? fmt::format("audio: {} callbacks since the save are replayed with their first times; the "
                                      "time of the audio callback is now {} callbacks behind the SDK's count",
                                      audio_back, np::det::AudioRewound())
      : audio_back == -1 ? std::string("audio: nothing saved (no audio lockstep counters)")
                         : std::string("audio: the lockstep counters are left as they are (DOA4_NP_SNAPTEST_AUDIO=leave)"));
  const XmaRestoreStats xs = LastXmaRestore();
  Out(xma_back >= 0 ? fmt::format("XMA decoder: the host state of {} of 320 contexts and {} bytes of context data, output and input buffers put back; changed since the save: context data {} bytes, output buffers {} bytes, input buffers {} of {} bytes{}", xma_back, SavedXmaGuestBytes(), xs.data_differ, xs.output_differ, xs.input_differ, xs.input_bytes, xs.too_large ? fmt::format(" ({} input buffers over 4 MB not copied)", xs.too_large) : std::string())
      : !s.xma_rewind ? std::string("XMA decoder: left as it is (DOA4_NP_SNAPTEST_XMA=leave)")
                      : std::string("XMA decoder: nothing saved (no audio system)"));
  ReleaseOthers(s);
}

// Logs how memory now differs from a copy of the first pass at the same point: by area, by run and by how much the
// values moved. Returns the number of differing words.
size_t Differences(const Snap& s, uint8_t* base, const std::vector<Chunk>& chunks, const std::vector<uint8_t>& buf,
                   const std::string& when) {
  const std::vector<uint32_t> words = ChangedWords(s, base, chunks, buf, true);
  std::vector<unsigned char> differs(kPages, 0);
  for (uint32_t w : words) differs[w >> kPageShift] = 1;
  const Census c = Count(differs.data(), kPages);
  Out(fmt::format("  {}: {} words in {} pages differ", when, words.size(), c.total));
  if (words.empty()) return 0;
  std::string areas;
  for (size_t a = 0; a < size_t(Area::kCount); ++a) {
    if (c.by_area[a]) areas += fmt::format("{}{} {}", areas.empty() ? "" : ", ", AreaName(Area(a)), c.by_area[a]);
  }
  Out("    by area: " + areas);
  Out("    runs: " + PagesText(words, 24));
  // the differing words by how much the second pass's value is above the first's (big-endian u32)
  struct Delta {
    uint32_t delta = 0;
    std::vector<uint32_t> addrs;
  };
  std::vector<Delta> deltas;
  for (uint32_t w : words) {
    const uint32_t d = Be32(base + w) - CopyValue(chunks, buf, w);
    auto it = std::find_if(deltas.begin(), deltas.end(), [&](const Delta& x) { return x.delta == d; });
    if (it == deltas.end()) {
      deltas.push_back(Delta{d, {}});
      it = deltas.end() - 1;
    }
    it->addrs.push_back(w);
  }
  std::stable_sort(deltas.begin(), deltas.end(), [](const Delta& a, const Delta& b) { return a.addrs.size() > b.addrs.size(); });
  for (size_t k = 0; k < deltas.size() && k < 10; ++k) {
    const Delta& d = deltas[k];
    Out(fmt::format("    {} words +{:X} (e.g. {})", d.addrs.size(), d.delta, WordsText(base, d.addrs, chunks, buf, 6)));
  }
  if (deltas.size() > 10) Out(fmt::format("    ... and {} other differences", deltas.size() - 10));
  // every differing word in address order (the first 64): the earliest point is where a cause is still visible
  if (words.size() <= 400) Out("    words: " + WordsText(base, words, chunks, buf, 64));
  return words.size();
}

void Report(Snap& s, uint8_t* base) {
  std::vector<bool> equal;
  bool all = s.h1.size() == s.h2.size();
  for (size_t k = 0; k < s.h1.size() && k < s.h2.size(); ++k) {
    equal.push_back(s.h1[k] == s.h2[k]);
    all = all && equal.back();
  }
  Out("fibers at the end of the second pass against the first: " + FiberText(s.fib_end1, Fibers(), nullptr));
  const std::vector<uint32_t> words = ChangedWords(s, base, s.end_chunks, s.end_buf, true);
  const bool pass = all && words.empty();
  s.equal_tests += pass;
  Out(fmt::format("test {} of {} (frames {}-{}): {} - hashes {}{}", s.tests_done + 1, s.cfg.count, s.at,
                  s.at + s.cfg.frames - 1, pass ? "PASS" : "FAIL", EqualText(equal),
                  s.outside ? fmt::format(" ({} pages were outside the snapshot)", s.outside) : ""));
  if (!words.empty()) Differences(s, base, s.end_chunks, s.end_buf, fmt::format("after {} frames", s.cfg.frames));
}

}  // namespace

void NoteD3DDevice(uint32_t device) {
  uint32_t none = 0;
  if (device) g_device.compare_exchange_strong(none, device, std::memory_order_acq_rel);
}

bool SnapActive() {
  static const bool on = [] {
    const char* v = std::getenv("DOA4_NP_SNAPTEST");
    std::string error;
    const SnapConfig c = ParseSnapConfig(v ? v : "", &error);
    if (!error.empty()) np::LogLine("[doa4][RB] snaptest: " + error + "; off");
    if (!c.on) return false;
    Snap& s = G();
    s.cfg = c;
    s.next_at = c.at;
    {
      // Round 21's store watch: words that follow the wall clock or the GPU ring, not the game. 82F6C9D0/D4: loop
      // counts of guest threads 9 and 11 (sub_829BC8F8, sub_829BC458), which wake on time; 8357A500-8357A960 (round 31: it runs on past A900): the
      // timebase (mftb) samples of sub_82765540; 8357C190: the main thread's pointer into the GPU command stream
      // (sub_82770488), which follows the live ring. "off": none.
      const char* nv = std::getenv("DOA4_NP_SNAPTEST_NOISE");
      const std::string spec = nv && *nv ? nv : "82F6C9D0-82F6C9D8,8357A500-8357A960,8357C190-8357C194,40195000-40196000";
      std::string shown;
      if (spec != "off") {
        size_t i = 0;
        while (i < spec.size()) {
          size_t j = spec.find(',', i);
          if (j == std::string::npos) j = spec.size();
          const std::string item = spec.substr(i, j - i);
          const size_t dash = item.find('-');
          if (dash != std::string::npos) {
            const uint32_t lo = uint32_t(std::strtoul(item.substr(0, dash).c_str(), nullptr, 16)) & ~3u;
            const uint32_t hi = (uint32_t(std::strtoul(item.substr(dash + 1).c_str(), nullptr, 16)) + 3u) & ~3u;
            if (hi > lo) {
              s.noise.push_back(Keep{lo, hi});
              shown += fmt::format(" {:08X}-{:08X}", lo, hi);
            }
          }
          i = j + 1;
        }
      }
      np::LogLine("[doa4][RB] snaptest: left live and out of the comparison (wall clock, GPU ring):" +
                  (shown.empty() ? std::string(" nothing") : shown));
      // 0.3.148: put back with the snapshot, left out of the comparison (round 51's store watch: the D3D state cache
      // on the main thread, timed against the GPU, the render path under 82733CF0, and the sound thread)
      {
        const char* iv = std::getenv("DOA4_NP_SNAPTEST_IGNORE");
        const std::string ispec =
            iv && *iv ? iv : "4001C680-4001C6A0,400246D0-400246F0,401CFDE0-401CFDF0,400E6DA0-400E6DB0,400EB5C0-400EB5E0";
        std::string ishown;
        if (ispec != "off") {
          size_t i2 = 0;
          while (i2 < ispec.size()) {
            size_t j2 = ispec.find(',', i2);
            if (j2 == std::string::npos) j2 = ispec.size();
            const std::string item = ispec.substr(i2, j2 - i2);
            const size_t dash = item.find('-');
            if (dash != std::string::npos) {
              const uint32_t lo = uint32_t(std::strtoul(item.substr(0, dash).c_str(), nullptr, 16)) & ~3u;
              const uint32_t hi = (uint32_t(std::strtoul(item.substr(dash + 1).c_str(), nullptr, 16)) + 3u) & ~3u;
              if (hi > lo) {
                s.ignore.push_back(Keep{lo, hi});
                ishown += fmt::format(" {:08X}-{:08X}", lo, hi);
              }
            }
            i2 = j2 + 1;
          }
        }
        np::LogLine("[doa4][RB] snaptest: put back but out of the comparison (render and sound bookkeeping):" +
                    (ishown.empty() ? std::string(" none") : ishown));
      }
    }
    const char* mode = std::getenv("DOA4_NP_SNAPTEST_MODE");
    s.full = mode && std::string(mode) == "full";
    const char* fence = std::getenv("DOA4_NP_SNAPTEST_FENCE");
    s.fence_rewind = fence && std::string(fence) == "rewind";
    const char* device = std::getenv("DOA4_NP_SNAPTEST_DEVICE");
    s.dev_restore = device && (std::string(device) == "restore" || std::string(device) == "state");
    s.dev_state_only = device && std::string(device) == "state";
    if (s.dev_restore) s.fence_rewind = true;  // the counter goes back with the device: the GPU's writeback must too
    if (const char* extra = std::getenv("DOA4_NP_SNAPTEST_DEVLIVE")) {
      std::string_view rest = extra;
      while (!rest.empty()) {
        const size_t comma = rest.find(',');
        uint32_t o = 0;
        if (ParseU32(Trim(rest.substr(0, comma)), &o) && o % 4 == 0 && o < kDeviceSize) s.dev_extra.push_back(o);
        rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
      }
    }
    const char* kobj = std::getenv("DOA4_NP_SNAPTEST_KOBJ");
    s.kobj_fix = !(kobj && std::string(kobj) == "leave");
    const char* phys = std::getenv("DOA4_NP_SNAPTEST_PHYS");
    s.phys_restore = phys && std::string(phys) == "restore";
    const char* pmr = std::getenv("DOA4_NP_SNAPTEST_PHYS_MAXRUN");
    s.phys_max_run = pmr && *pmr ? uint32_t(std::strtoul(pmr, nullptr, 10)) * 1024u : 0;
    const char* ch = std::getenv("DOA4_NP_SNAPTEST_CHAIN");
    s.chain = ch && *ch ? uint32_t(std::strtoul(ch, nullptr, 10)) : 0;
    if (s.chain >= s.cfg.frames) s.chain = s.cfg.frames ? s.cfg.frames - 1 : 0;
    const char* dl = std::getenv("DOA4_NP_SNAPTEST_DELTA");
    s.delta_restore = dl && std::string(dl) == "restore";
    const char* hold = std::getenv("DOA4_NP_SNAPTEST_HOLD");
    s.hold = !(hold && std::string(hold) == "off");
    const char* audio = std::getenv("DOA4_NP_SNAPTEST_AUDIO");
    s.audio_rewind = !(audio && std::string(audio) == "leave");
    const char* xma = std::getenv("DOA4_NP_SNAPTEST_XMA");
    s.xma_rewind = !(xma && std::string(xma) == "leave");
    const char* stk = std::getenv("DOA4_NP_SNAPTEST_STACKS");
    s.stacks_fix = !(stk && std::string(stk) == "leave");
    const char* regs = std::getenv("DOA4_NP_SNAPTEST_REGS");
    s.regs_fix = !(regs && std::string(regs) == "leave");
    const char* drf = std::getenv("DOA4_NP_SNAPTEST_DEVREFS");
    s.dev_refs_fix = !(drf && std::string(drf) == "leave");
    const char* fib = std::getenv("DOA4_NP_SNAPTEST_FIBERS");
    s.fibers_fix = !(fib && std::string(fib) == "leave");
    const char* heaps = std::getenv("DOA4_NP_SNAPTEST_HEAPS");
    s.heaps_fix = !(heaps && std::string(heaps) == "leave");
    const char* stash = std::getenv("DOA4_NP_SNAPTEST_STASHES");
    s.mask_stashes = !(stash && std::string(stash) == "hash");
    const char* wst = std::getenv("DOA4_NP_SNAPTEST_WSTACKS");
    s.mask_wstacks = !(wst && std::string(wst) == "hash");
    const char* bi = std::getenv("DOA4_NP_SNAPTEST_BASE");
    s.base_image = !(bi && std::string(bi) == "off");
    const char* xd = std::getenv("DOA4_NP_SNAPTEST_XEXDATA");
    s.xex_all = xd && std::string(xd) == "all";
    const char* pl = std::getenv("DOA4_NP_SNAPTEST_PAGELIST");
    s.pagelist_cache = !(pl && std::string(pl) == "fresh");
    const char* thr = std::getenv("DOA4_NP_SNAPTEST_THREADS");
    s.threads_fix = !(thr && std::string(thr) == "restore");
    if (const char* d = std::getenv("DOA4_NP_SNAPTEST_DIFFAT")) {
      const unsigned long v = std::strtoul(d, nullptr, 10);
      if (v >= 1 && v <= c.frames) s.diff_at = uint32_t(v);
    }
    std::memset(doa4_wmap, 0, sizeof doa4_wmap);  // what boot wrote before the session is not known page by page
    WatchSetup();
    np::LogLine(fmt::format("[doa4][RB] snaptest: on - {} tests of {} frames, the first entering frame {}, then every {} "
                            "frames; snapshot of {}",
                            c.count, c.frames, c.at, c.every,
                            s.full ? "every committed page (DOA4_NP_SNAPTEST_MODE=full)" : "the pages the game's code wrote"));
    return true;
  }();
  return on;
}

// The heaps' page tables (round 23): MmAllocatePhysicalMemoryEx and MmFreePhysicalMemory are the SDK's, and its
// allocator state lives in the host (BaseHeap::page_table_), outside guest memory. A sound voice started during the
// first pass took a buffer (FFBF7000 in round 23's test from frame 4344); after the load the guest no longer knew of
// it but the heap still did, so the replay's voice got another one (FFBEF000) and played differently, and every
// rewind leaked what the first pass had allocated. The save keeps the page tables of the physical memory views
// (0xA0000000, 0xC0000000, 0xE0000000) and of the physical heap behind them; the load puts them back. The virtual
// heaps are compared only (the SDK allocates its own objects there).
namespace {

struct HeapPeek : rex::memory::BaseHeap {
  static constexpr auto kTable = &HeapPeek::page_table_;
  static constexpr auto kUnreserved = &HeapPeek::unreserved_page_count_;
  static constexpr auto kMutex = &HeapPeek::heap_mutex_;
  static constexpr auto kShift = &HeapPeek::page_size_shift_;
};
struct PhysPeek : rex::memory::PhysicalHeap {
  static constexpr auto kParent = &PhysPeek::parent_heap_;
};

rex::memory::Memory* SnapMem() {
  auto* ks = rex::system::kernel_state();
  return ks ? ks->memory() : nullptr;
}

constexpr uint32_t kRestoredHeaps[] = {0xA0000000u, 0xC0000000u, 0xE0000000u};
constexpr uint32_t kComparedHeaps[] = {0x00010000u, 0x40000000u, 0x80000000u, 0x90000000u};

rex::memory::BaseHeap* SnapHeap(uint32_t addr, bool physical_parent) {
  rex::memory::Memory* mem = SnapMem();
  if (!mem) return nullptr;
  rex::memory::BaseHeap* h = mem->LookupHeap(physical_parent ? 0xA0000000u : addr);
  if (!h || !physical_parent) return h;
  if (h->heap_base() != 0xA0000000u) return nullptr;  // the 0xA0000000 view is a PhysicalHeap (xmemory.cpp)
  auto* ph = static_cast<rex::memory::PhysicalHeap*>(h);
  return static_cast<rex::memory::BaseHeap*>(ph->*PhysPeek::kParent);
}

void SaveHeaps(Snap& s) { TakeHeaps(&s.heaps); }

// 0.3.144: the committed, writable parts of the marked pages, from the SDK's page tables (what it committed and
// protected through VirtualAlloc / VirtualProtect) instead of a VirtualQuery per run; each harness save checks it
// against VirtualQuery afterwards.
// 0.3.145: round 47 found marked pages the tables do not show as committed and writable that Windows does (first at
// 0x401B0000, 256 KB, holding 401CFDE8), so a save missed them. A marked page has been written by the game, so any
// marked page the tables do not show as committed and writable is asked of Windows, as before 0.3.144.
uint32_t g_heap_pages = 0, g_asked_pages = 0, g_asked_runs = 0;  // the last save's split
size_t CaptureByHeaps(uint8_t* base, const unsigned char* map, std::vector<Chunk>* chunks, std::vector<uint8_t>* buf) {
  chunks->clear();
  size_t bytes = 0;
  g_heap_pages = g_asked_pages = g_asked_runs = 0;
  const auto Add = [&](uint32_t a, uint32_t n) {
    if (!chunks->empty() && chunks->back().addr + chunks->back().len == a) {
      chunks->back().len += n;
    } else {
      chunks->push_back(Chunk{a, n, bytes});
    }
    bytes += n;
  };
  uint32_t ask_a = 0, ask_n = 0;  // a run of marked pages to ask Windows about
  const auto Ask = [&]() {
    if (!ask_n) return;
    ++g_asked_runs;
    ForCommitted(base, ask_a, ask_n, [&](uint32_t a, uint32_t n) { Add(a, n); });
    ask_n = 0;
  };
  rex::memory::BaseHeap* h = nullptr;
  for (const Range& r : Runs(map, kPages)) {
    for (uint32_t p = r.first_page; p < r.first_page + r.pages; ++p) {
      const uint32_t a = p << kPageShift;
      if (!h || a < h->heap_base() || uint64_t(a) >= uint64_t(h->heap_base()) + h->heap_size()) h = SnapHeap(a, false);
      bool ok = false;
      if (h && a >= h->heap_base()) {
        const auto& table = h->*HeapPeek::kTable;
        const size_t i = (a - h->heap_base()) >> (h->*HeapPeek::kShift);
        if (i < table.size()) {
          const rex::memory::PageEntry& e = table[i];
          ok = (e.state & rex::memory::kMemoryAllocationCommit) && (e.current_protect & rex::memory::kMemoryProtectWrite);
        }
      } else {
        h = nullptr;
      }
      if (ok) {
        Ask();
        ++g_heap_pages;
        Add(a, kPage);
      } else {
        if (ask_n && ask_a + ask_n == a) {
          ask_n += kPage;
        } else {
          Ask();
          ask_a = a;
          ask_n = kPage;
        }
        ++g_asked_pages;
      }
    }
  }
  Ask();
  if (buf->size() < bytes) buf->resize(bytes);
  for (const Chunk& c : *chunks) std::memcpy(buf->data() + c.off, base + c.addr + HostOff(c.addr), c.len);
  return bytes;
}

// 0.3.146: whether the SDK's page table has a page committed and writable now
bool HeapWritable(uint32_t a) {
  rex::memory::BaseHeap* h = SnapHeap(a, false);
  if (!h || a < h->heap_base()) return false;
  const auto& table = h->*HeapPeek::kTable;
  const size_t i = (a - h->heap_base()) >> (h->*HeapPeek::kShift);
  if (i >= table.size()) return false;
  const rex::memory::PageEntry& e = table[i];
  return (e.state & rex::memory::kMemoryAllocationCommit) && (e.current_protect & rex::memory::kMemoryProtectWrite);
}

// 0.3.153: what a per-frame save would copy: the pages marked since the last boundary that the snapshot covers (its
// areas, and the physical pages the save holds), committed and writable. Clears the marks it reads. Returns the pages.
uint32_t DeltaSave(Snap& s, uint8_t* base, double* ms) {
  const auto t0 = std::chrono::steady_clock::now();
  uint32_t n = 0;
  const uint64_t* words = reinterpret_cast<const uint64_t*>(s.delta);
  for (uint32_t w = 0; w < kPages / 8; ++w) {
    if (!words[w]) continue;
    for (uint32_t k = 0; k < 8; ++k) {
      const uint32_t page = w * 8 + k;
      if (!s.delta[page]) continue;
      s.delta[page] = 0;
      if (!(SnapPage(page, 0, 0) || (page >= (0xA0000000u >> kPageShift) && s.phys_map[page]))) continue;
      const uint32_t a = page << kPageShift;
      if (!HeapWritable(a)) continue;
      if (s.delta_buf.size() < size_t(n + 1) * kPage) s.delta_buf.resize(std::max<size_t>(size_t(n + 1) * kPage, s.delta_buf.size() * 2));
      std::memcpy(s.delta_buf.data() + size_t(n) * kPage, base + a + HostOff(a), kPage);
      ++n;
    }
  }
  *ms = MsSince(t0);
  return n;
}

// 0.3.146: what the page table kept at the save says about a page
std::string SavedEntryText(const Snap& s, uint32_t a) {
  rex::memory::BaseHeap* h = SnapHeap(a, false);
  if (!h || a < h->heap_base()) return "no heap";
  for (const Snap::HeapTable& t : s.heaps) {
    if (!t.addr || SnapHeap(t.addr, false) != h) continue;
    const size_t i = (a - h->heap_base()) >> (h->*HeapPeek::kShift);
    if (i >= t.table.size()) return "past the kept table";
    rex::memory::PageEntry e;
    e.qword = t.table[i];
    return fmt::format("state {} protect {}, region {:05X}000+{:X} pages", uint32_t(e.state), uint32_t(e.current_protect),
                       uint32_t(e.base_address), uint32_t(e.region_page_count));
  }
  return "its heap's table was not kept";
}

// 0.3.145: what the SDK's page table says about a page, for the harness's list check
std::string HeapEntryText(uint32_t a) {
  rex::memory::BaseHeap* h = SnapHeap(a, false);
  if (!h || a < h->heap_base()) return "no heap";
  const auto& table = h->*HeapPeek::kTable;
  const size_t i = (a - h->heap_base()) >> (h->*HeapPeek::kShift);
  if (i >= table.size()) return "past the heap's table";
  const rex::memory::PageEntry& e = table[i];
  return fmt::format("heap {:08X} state {} protect {} (allocated {}), region {:05X}000+{:X} pages", h->heap_base(),
                     uint32_t(e.state), uint32_t(e.current_protect), uint32_t(e.allocation_protect),
                     uint32_t(e.base_address), uint32_t(e.region_page_count));
}

void TakeHeaps(std::vector<Snap::HeapTable>* out) {
  out->clear();
  auto keep = [&](uint32_t addr, bool parent) {
    rex::memory::BaseHeap* h = SnapHeap(addr, parent);
    if (!h) return;
    std::lock_guard<std::recursive_mutex> lock(h->*HeapPeek::kMutex);
    Snap::HeapTable t;
    t.addr = parent ? 0u : addr;
    const auto& table = h->*HeapPeek::kTable;
    t.table.resize(table.size());
    for (size_t i = 0; i < table.size(); ++i) t.table[i] = table[i].qword;
    t.unreserved = h->*HeapPeek::kUnreserved;
    out->push_back(std::move(t));
  };
  keep(0, true);
  for (uint32_t a : kRestoredHeaps) keep(a, false);
  for (uint32_t a : kComparedHeaps) keep(a, false);
}

void LoadHeaps(Snap& s) {
  std::string text;
  size_t put_back = 0;
  auto global = rex::thread::global_critical_region::AcquireDirect();
  for (const Snap::HeapTable& t : s.heaps) {
    const bool parent = t.addr == 0;
    rex::memory::BaseHeap* h = SnapHeap(t.addr, parent);
    if (!h) continue;
    bool restore = s.heaps_fix && parent;
    for (uint32_t a : kRestoredHeaps) restore = restore || (s.heaps_fix && t.addr == a);
    std::lock_guard<std::recursive_mutex> lock(h->*HeapPeek::kMutex);
    auto& table = h->*HeapPeek::kTable;
    if (table.size() != t.table.size()) continue;
    size_t taken = 0, given = 0, other = 0;  // pages allocated since the save, freed since, changed otherwise
    for (size_t i = 0; i < table.size(); ++i) {
      const uint64_t was = t.table[i], now = table[i].qword;
      if (was == now) continue;
      rex::memory::PageEntry w;
      w.qword = was;
      rex::memory::PageEntry n;
      n.qword = now;
      if (!w.state && n.state) ++taken;
      else if (w.state && !n.state) ++given;
      else ++other;
      if (!restore) continue;
      table[i].qword = was;
      if (w.state & rex::memory::kMemoryAllocationCommit) {
        // the host side of a page given back during the first pass may have been protected (protect_on_release)
        rex::memory::PageAccess access = rex::memory::PageAccess::kNoAccess;
        if ((w.current_protect & rex::memory::kMemoryProtectRead) &&
            (w.current_protect & rex::memory::kMemoryProtectWrite)) {
          access = rex::memory::PageAccess::kReadWrite;
        } else if (w.current_protect & rex::memory::kMemoryProtectRead) {
          access = rex::memory::PageAccess::kReadOnly;
        }
        const uint32_t shift = h->*HeapPeek::kShift;
        rex::memory::Protect(h->TranslateRelative(size_t(i) << shift), h->page_size(), access, nullptr);
      }
    }
    if (restore) {
      h->*HeapPeek::kUnreserved = t.unreserved;
      put_back += taken + given + other;
    }
    if (taken + given + other) {
      text += fmt::format("{}{} ({} KB pages): {} allocated, {} freed, {} changed{}", text.empty() ? "" : "; ",
                          parent ? std::string("physical") : fmt::format("{:08X}", h->heap_base()),
                          h->page_size() / 1024, taken, given, other, restore ? ", put back" : "");
    }
  }
  Out(fmt::format("heap page tables since the save: {}{}", text.empty() ? std::string("no change") : text,
                  !s.heaps_fix ? " (DOA4_NP_SNAPTEST_HEAPS=leave: none put back)" : ""));
}

// The end of the replay against the end of the first pass (round 25): a page one pass allocated and the other did not
// shows an allocation that went another way in the replay (or failed).
void CompareHeaps(const Snap& s) {
  std::string text;
  for (const Snap::HeapTable& t : s.heaps_end) {
    const bool parent = t.addr == 0;
    rex::memory::BaseHeap* h = SnapHeap(t.addr, parent);
    if (!h) continue;
    std::lock_guard<std::recursive_mutex> lock(h->*HeapPeek::kMutex);
    const auto& table = h->*HeapPeek::kTable;
    if (table.size() != t.table.size()) continue;
    const uint32_t shift = h->*HeapPeek::kShift;
    const uint32_t hb = parent ? 0u : h->heap_base();
    size_t only1 = 0, only2 = 0, other = 0;
    std::string eg;
    int shown = 0;
    for (size_t i = 0; i < table.size(); ++i) {
      rex::memory::PageEntry w, n;
      w.qword = t.table[i];
      n.qword = table[i].qword;
      if (w.qword == n.qword) continue;
      const char* what = "changed";
      if (w.state && !n.state) { ++only1; what = "first pass only"; }
      else if (!w.state && n.state) { ++only2; what = "replay only"; }
      else ++other;
      if (shown++ < 8) eg += fmt::format(" {:08X} {}", hb + (uint32_t(i) << shift), what);
    }
    if (only1 + only2 + other) {
      text += fmt::format("{}{}: {} pages allocated in the first pass only, {} in the replay only, {} otherwise changed (e.g.{})",
                          text.empty() ? "" : "; ", parent ? std::string("physical") : fmt::format("{:08X}", h->heap_base()),
                          only1, only2, other, eg);
    }
  }
  Out("heap page tables at the end of the replay against the first pass: " + (text.empty() ? std::string("the same") : text));
}

}  // namespace

// The main thread's registers (round 22): the frame hook runs inside the game's loop, so values left in its registers
// at the boundary (VMX registers holding last frame's camera, which a fiber switch then saves to memory) come along
// into the next frame. The save keeps the whole PPCContext; the load puts it back, so the replay starts with them too.
void SaveRegs(Snap& s, const ::PPCContext* ctx) {
  s.regs.assign(sizeof(::PPCContext), 0);
  if (ctx) std::memcpy(s.regs.data(), ctx, sizeof(::PPCContext));
  else s.regs.clear();
}

void LoadRegs(Snap& s, ::PPCContext* ctx) {
  if (!ctx || s.regs.size() != sizeof(::PPCContext)) {
    Out("registers: none saved, left as they are");
    return;
  }
  const uint8_t* now = reinterpret_cast<const uint8_t*>(ctx);
  size_t differ = 0;
  for (size_t o = 0; o + 8 <= s.regs.size(); o += 8) differ += std::memcmp(now + o, s.regs.data() + o, 8) != 0;
  ::PPCContext saved;
  std::memcpy(&saved, s.regs.data(), sizeof saved);
  const bool same_stack = saved.r1.u32 == ctx->r1.u32;
  if (!s.regs_fix || !same_stack) {
    Out(fmt::format("registers: {} of {} 8-byte words of the main thread's context differ from the save; left as they "
                    "are ({})",
                    differ, s.regs.size() / 8,
                    !same_stack ? fmt::format("the stack pointer moved: {:08X} at the save, {:08X} now", saved.r1.u32,
                                              ctx->r1.u32)
                                : std::string("DOA4_NP_SNAPTEST_REGS=leave")));
    return;
  }
  std::memcpy(ctx, s.regs.data(), sizeof(::PPCContext));
  Out(fmt::format("registers: {} of {} 8-byte words of the main thread's context differed from the save; put back",
                  differ, s.regs.size() / 8));
}

}  // namespace doa4::rb
// 1 while a replay frame leaves the 82370638 job's items out (np_det_workers.cpp). DOA4_NP_SNAPTEST_SKIPJOB=<n>: all
// replay frames but the last n (0: all of them); unset: never.
extern "C" std::atomic<int> doa4_rb_skip_job{0};
namespace doa4::rb {
namespace {
int SkipTail() {
  static const int tail = [] {
    const char* e = std::getenv("DOA4_NP_SNAPTEST_SKIPJOB");
    return e && *e ? int(std::strtol(e, nullptr, 10)) : -1;
  }();
  return tail;
}
// Before the replay's frame `i` (1-based) runs.
// 0.3.154: a frame save (see Snap::chain). The other threads are held as in Save.
void FrameSave(Snap& s, uint8_t* base, const ::PPCContext* ctx, uint32_t frame) {
  std::string tm;
  const auto t0 = std::chrono::steady_clock::now();
  auto lap = t0;
  const auto Lap = [&](const char* what) {
    tm += fmt::format("{}{} {:.2f}", tm.empty() ? "" : ", ", what, MsSince(lap));
    lap = std::chrono::steady_clock::now();
  };
  HoldOthers(s, "frame save");
  Lap("hold the other threads");
  FoldMarks(s);  // what the other threads wrote since the boundary
  uint32_t n = 0, added = 0, phys = 0;
  const auto Find = [](const std::vector<Chunk>& v, uint32_t a) -> const Chunk* {
    auto it = std::upper_bound(v.begin(), v.end(), a, [](uint32_t x, const Chunk& c) { return x < c.addr; });
    if (it == v.begin()) return nullptr;
    const Chunk& c = *std::prev(it);
    return a < c.addr + c.len ? &c : nullptr;
  };
  if (s.buf.capacity() < s.buf.size() + (8u << 20)) s.buf.reserve(s.buf.size() + (32u << 20));
  const uint64_t* words = reinterpret_cast<const uint64_t*>(s.delta);
  for (uint32_t w = 0; w < kPages / 8; ++w) {
    if (!words[w]) continue;
    for (uint32_t k = 0; k < 8; ++k) {
      const uint32_t page = w * 8 + k;
      if (!s.delta[page]) continue;
      s.delta[page] = 0;
      const uint32_t a = page << kPageShift;
      if (page >= (0xA0000000u >> kPageShift)) {
        if (!s.phys_map[page]) continue;
        const Chunk* c = Find(s.phys_chunks, a);
        if (!c) continue;
        std::memcpy(s.phys_buf.data() + c->off + (a - c->addr), base + a + HostOff(a), kPage);
        ++phys;
        continue;
      }
      if (s.saved[page]) {
        const Chunk* c = Find(s.chunks, a);
        if (!c) continue;  // marked for the snapshot but not committed at the save
        std::memcpy(s.buf.data() + c->off + (a - c->addr), base + a + HostOff(a), kPage);
        ++n;
        continue;
      }
      if (!SnapPage(page, 0, 0) || !HeapWritable(a)) continue;
      // first written since the save: the snapshot holds it from now on
      const size_t off = s.buf.size();
      s.buf.resize(off + kPage);
      std::memcpy(s.buf.data() + off, base + a + HostOff(a), kPage);
      auto at = std::upper_bound(s.chunks.begin(), s.chunks.end(), a, [](uint32_t x, const Chunk& c) { return x < c.addr; });
      s.chunks.insert(at, Chunk{a, kPage, off});
      s.saved[page] = 1;
      ++added;
    }
  }
  std::memset(s.test, 0, sizeof s.test);  // the marks since the snapshot start again
  Lap("pages");
  if (s.dev) s.dev_save.assign(base + s.dev, base + s.dev_end);
  s.fence_at_save = ReadFence(s, base).issued;
  np::det::SaveClocks();
  np::det::SaveAudio();
  Lap("device, clocks, audio");
  s.xma_saved = s.xma_rewind && SaveXma(base);
  Lap("XMA");
  s.kobj_save = KernelObjects();
  Lap("kernel objects");
  SaveStacks(s, base);
  s.wstacks.clear();
  for (const auto& st : s.stacks) {
    if (st.start == 0x82370638) s.wstacks.emplace_back(st.low, st.high);
  }
  Lap("thread stacks");
  SaveFiberStacks(s, base);
  Lap("fiber stacks");
  s.fib_save = Fibers();
  if (s.fibers_fix) {
    uint32_t fo[4] = {};
    doa4_fibers_save(fo);
  }
  Lap("host fibers");
  SaveHeaps(s);
  Lap("heap page tables");
  SaveRegs(s, ctx);
  ReleaseOthers(s);
  Lap("registers, release the threads");
  const double total = MsSince(t0);
  s.frame_save_ms.push_back(float(total));
  s.frame_save_pages.push_back(float(n + added + phys));
  s.frame_save_new_pages += added;
  Out(fmt::format("frame save entering frame {}: {} pages ({:.1f} MB; {} new to the snapshot, {} physical), {:.2f} ms: {}",
                  frame, n + added + phys, (n + added + phys) * double(kPage) / 1048576.0, added, phys, total, tm));
}

void SetSkip(const Snap& s, uint32_t i) {
  const int tail = SkipTail();
  const bool on = tail >= 0 && int(i) <= int(s.cfg.frames) - tail;
  doa4_rb_skip_job.store(on ? 1 : 0, std::memory_order_relaxed);
}
}  // namespace

void SnapStepTime(int step, double ms) {
  if (step < 0 || step >= kLoopSteps) return;
  Snap& s = G();
  const int kind = s.phase == 1 ? 1 : s.phase == 2 ? 2 : 0;
  auto& v = s.step_ms[kind][step];
  if (v.size() < 200000) v.push_back(float(ms));
  if (step == 4) {  // the end of sub_824F4878: this frame's calls go to its kind; a callee not called counts 0
    ++s.call_frames[kind];
    double callees = 0;
    for (const auto& c : s.call_now) {
      auto& w = s.call_ms[kind][c.first];
      if (w.size() < 200000) w.push_back(float(c.second));
      callees += c.second;
    }
    auto& self = s.call_ms[kind][0];  // 0: the function's own time, outside its calls
    if (self.size() < 200000) self.push_back(float(std::max(0.0, ms - callees)));
    s.call_now.clear();
  }
}

void SnapCallTime(uint32_t fn, double ms) {
  Snap& s = G();
  for (auto& c : s.call_now) {
    if (c.first == fn) {
      c.second += ms;
      return;
    }
  }
  s.call_now.emplace_back(fn, ms);
}

SnapStep SnapBoundary(uint32_t frame, uint8_t* base, uint8_t fight_state, ::PPCContext* ctx) {
  Snap& s = G();
  CensusStep(frame);
  FoldMarks(s);
  SnapStep step;
  if (s.phase == 0 && s.tests_done < s.cfg.count && frame == s.next_at) {
    s.at = frame;
    Save(s, base, frame, fight_state);
    SaveRegs(s, ctx);
    std::memset(s.delta, 0, sizeof s.delta);
    s.delta_test.clear();
    s.base_i = 0;
    s.phase = 1;
    s.i = 1;
    step.record = true;
    return step;
  }
  if (s.phase == 1) {
    if (!(s.chain && s.i <= s.chain)) {
      double dms = 0;
      const uint32_t dp = DeltaSave(s, base, &dms);
      s.delta_test.emplace_back(dp, float(dms));
      s.delta_pages_all.push_back(float(dp));
      s.delta_ms_all.push_back(float(dms));
    }
    s.h1.push_back(Hash(s, base));
    if (s.i == (g_watch_all ? s.cfg.frames : 1)) WatchReport(base, fmt::format("first pass, frame {}{}", s.at, g_watch_all ? fmt::format("-{}", s.at + s.cfg.frames - 1) : std::string()).c_str());
    if (s.i == s.diff_at && s.cfg.frames > 1) CaptureTestPages(s, base, &s.b1_chunks, &s.b1_buf, nullptr);
    if (s.chain && s.i <= s.chain && s.i < s.cfg.frames) {
      FrameSave(s, base, ctx, s.at + s.i);
      s.base_i = s.i;
    }
    if (s.i < s.cfg.frames) {
      ++s.i;
      step.record = true;
      return step;
    }
    // the end of the first pass: keep it, put the snapshot back, run the same frames again
    EndFirstPass(s, base);
    Load(s, base);
    LoadRegs(s, ctx);
    // 0.3.154: the snapshot is the state entering frame at+base_i; the boundaries before it have no replay
    s.h2.assign(s.h1.begin(), s.h1.begin() + std::min<size_t>(s.base_i, s.h1.size()));
    s.h2.push_back(Hash(s, base));
    if (s.h1.size() > s.base_i && s.h2[s.base_i] != s.h1[s.base_i]) {
      Differences(s, base, s.chunks, s.buf, fmt::format("test {}, right after the load (frame {})", s.tests_done + 1, s.at + s.base_i));
    }
    if (s.base_i) {
      Out(fmt::format("the load went back to frame {} ({} frame saves after the test's save at {}); frames {}-{} are "
                      "replayed", s.at + s.base_i, s.base_i, s.at, s.at + s.base_i, s.at + s.cfg.frames - 1));
    }
    s.phase = 2;
    s.i = s.base_i + 1;
    SetSkip(s, s.i);
    if (SkipTail() >= 0) {
      Out(fmt::format("replay leaves the 82370638 job's items out on frames 1-{} of {}",
                      std::max(0, int(s.cfg.frames) - SkipTail()), s.cfg.frames));
    }
    step.rewind = true;
    step.frame = s.at + s.base_i;
    step.replay = true;
    step.input = &s.inputs[s.base_i];
    return step;
  }
  if (s.phase == 2) {
    s.h2.push_back(Hash(s, base));
    if (s.i == (g_watch_all ? s.cfg.frames : 1)) WatchReport(base, fmt::format("replay (and the load), frame {}{}", s.at, g_watch_all ? fmt::format("-{}", s.at + s.cfg.frames - 1) : std::string()).c_str());
    if (s.i == s.diff_at && s.cfg.frames > 1) {
      Differences(s, base, s.b1_chunks, s.b1_buf,
                  s.diff_at == 1 ? fmt::format("test {}, after the first replayed frame (frame {})", s.tests_done + 1, s.at)
                                 : fmt::format("test {}, after {} replayed frames (frames {}-{})", s.tests_done + 1,
                                               s.diff_at, s.at, s.at + s.diff_at - 1));
    }
    if (s.i < s.cfg.frames) {
      step.replay = true;
      step.input = &s.inputs[s.i];
      ++s.i;
      SetSkip(s, s.i);
      return step;
    }
    doa4_rb_skip_job.store(0, std::memory_order_relaxed);
    CompareHeaps(s);
    Report(s, base);
    ++s.tests_done;
    s.phase = 0;
    s.next_at = frame + s.cfg.every;
    if (s.tests_done == s.cfg.count) {
      Out(fmt::format("done: {} of {} tests passed", s.equal_tests, s.cfg.count));
      {
        // 0.3.149: the main loop's steps, by kind of frame
        static const char* kStep[kLoopSteps] = {"frame hook and timing (824F4498)", "824F0F78", "824F0B20", "824F34D8",
                                                "the game (824F4878)", "end of frame and present (824F4398)"};
        static const char* kKind[3] = {"other frames", "first passes", "replays"};
        for (int k = 0; k < 3; ++k) {
          std::string line;
          for (int st = 0; st < kLoopSteps; ++st) {
            std::vector<float> v = s.step_ms[k][st];
            if (v.empty()) continue;
            std::sort(v.begin(), v.end());
            line += fmt::format("{}{} {:.2f}/{:.2f}", line.empty() ? "" : ", ", kStep[st], v[v.size() / 2],
                                v[v.size() * 9 / 10]);
          }
          if (!line.empty())
            Out(fmt::format("main loop, {} ({} frames), median/90th ms: {}", kKind[k], s.step_ms[k][4].size(), line));
          // 0.3.150: sub_824F4878's calls, the largest by mean per frame (frames without a call count 0)
          if (s.call_frames[k]) {
            struct Row { uint32_t fn; double mean, med, p90; size_t n; };
            std::vector<Row> rows;
            for (auto& [fn, w0] : s.call_ms[k]) {
              std::vector<float> w = w0;
              const size_t n = w.size();
              w.resize(std::max<size_t>(w.size(), s.call_frames[k]), 0.0f);
              std::sort(w.begin(), w.end());
              double sum = 0;
              for (float x : w) sum += x;
              rows.push_back({fn, sum / w.size(), w[w.size() / 2], w[w.size() * 9 / 10], n});
            }
            std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.mean > b.mean; });
            std::string cl;
            for (size_t r = 0; r < rows.size() && r < 16; ++r) {
              cl += fmt::format("{}{} {:.2f} ({:.2f}/{:.2f}, in {} frames)", r ? ", " : "",
                                rows[r].fn ? fmt::format("{:08X}", rows[r].fn) : std::string("own"), rows[r].mean,
                                rows[r].med, rows[r].p90, rows[r].n);
            }
            Out(fmt::format("  824F4878's calls, {} ({} frames), mean (median/90th) ms per frame: {}", kKind[k],
                            s.call_frames[k], cl));
          }
        }
      }
      if (s.base_image) Out(fmt::format("base image: {} pages put back at loads, {} it did not hold", s.base_restored, s.base_missing));
      if (s.xex_all) Out(fmt::format("XEX data: {} committed, writable pages not yet written were saved too at the last save", s.xex_pages));
      if (!s.frame_save_ms.empty()) {
        std::vector<float> fm = s.frame_save_ms, fp = s.frame_save_pages;
        std::sort(fm.begin(), fm.end());
        std::sort(fp.begin(), fp.end());
        Out(fmt::format("frame saves ({}; DOA4_NP_SNAPTEST_CHAIN={}, each load went back {} frames): ms median {:.2f}, "
                        "90th {:.2f}, most {:.2f}; pages median {:.0f}, most {:.0f}; {} pages new to their snapshot",
                        fm.size(), s.chain, s.cfg.frames - s.chain, fm[fm.size() / 2], fm[fm.size() * 9 / 10], fm.back(),
                        fp[fp.size() / 2], fp.back(), s.frame_save_new_pages));
      }
      if (!s.delta_ms_all.empty()) {
        std::vector<float> dp = s.delta_pages_all, dm = s.delta_ms_all;
        std::sort(dp.begin(), dp.end());
        std::sort(dm.begin(), dm.end());
        Out(fmt::format("per-frame saves ({} frames): pages median {:.0f} ({:.1f} MB), 90th {:.0f}, most {:.0f}; ms median "
                        "{:.2f}, 90th {:.2f}, most {:.2f}", dp.size(), dp[dp.size() / 2],
                        dp[dp.size() / 2] * double(kPage) / 1048576.0, dp[dp.size() * 9 / 10], dp.back(),
                        dm[dm.size() / 2], dm[dm.size() * 9 / 10], dm.back()));
        Out(fmt::format("loads ({}): {} pages differed from their save, {} of them not marked as written{}", s.loads,
                        s.changed_pages, s.unmarked_pages,
                        s.delta_restore ? fmt::format("; {} pages copied back by their marks (DOA4_NP_SNAPTEST_DELTA=restore)",
                                                      s.delta_restored_pages)
                                        : std::string()));
      }
      Out(fmt::format("page list: kept at {} saves, made at {} ({} with new marked pages, {} with changed heap tables; "
                      "{}), {} differed from a fresh one", s.pagelist_hits, s.pagelist_misses, s.pagelist_new_marks,
                      s.pagelist_new_heaps,
                      s.pagelist_cache ? "made from the heap tables" : "made by VirtualQuery: DOA4_NP_SNAPTEST_PAGELIST=fresh",
                      s.pagelist_bad));
      s.phase = 3;
    }
  }
  return step;
}

void SnapRecordInput(const np::FrameInput& input) { G().inputs.push_back(input); }

// The D3D device's guest address (0: not seen yet), for the fiber profile's command stream count (doa4_app_hooks.cpp).
extern "C" uint32_t doa4_rb_device() { return g_device.load(std::memory_order_acquire); }

#endif  // DOA4_RB_HOST_TEST

}  // namespace doa4::rb
