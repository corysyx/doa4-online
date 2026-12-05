// DOA4 netplay phase 0: the record / replay / hash session; phase 1 (Task 12): the online mode. See np_session.h.
//
// Hooks (weak-alias overrides of the game's functions, phase0_facts.md 1-2):
//   sub_824F4498  pre-wrap = the frame hook: its only caller is the main-loop
//                 head loc_824F41F4, so it runs once per loop pass, before the
//                 GPU begin, the pad poll, the update/draw and the present.
//   sub_82792040  the game's only XamInputGetState path (users 0-3): in a
//                 session it returns the staged input of the frame.
//   sub_82792038  XamInputGetCapabilities (called on connection changes).
// Outside a session every hook calls the original at once.

#include "np_session.h"
#include "rb_wmap.h"
#include "rb_snap.h"
#include "np_digest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <xmmintrin.h>

#include <rex/cvar.h>
#include <rex/graphics/graphics_system.h>
#include <rex/hash.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/ppc/context.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "generated/default/dead_or_alive_4_init.h"

#include "../doa4_gamefiles.h"
#include "../doa4_intro_skip.h"
#include "../doa4_lagtrace.h"
#include "../doa4_language_hooks.h"
#include "../doa4_online_item_block.h"
#include "../doa4_pause_reset.h"
#include "../doa4_photo_win.h"
#include "../doa4_tweaks.h"
#include "../doa4_unlocks.h"
#include "../doa4_update_notice.h"
#include "np_core.h"
#include "np_start_rules.h"
#include "np_title_mask.h"
#include "np_det.h"
#include "np_det_internal.h"
#include "np_exec.h"
#include "np_restart.h"
#include "np_gekko.h"
#include "np_rules.h"
#include "np_selftest.h"
#include "np_transport.h"

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#ifdef DOA4_PGO_DUMP
extern "C" int __llvm_profile_dump(void);  // the clang profile runtime (docs/PGO.md, instrumented build only)
#endif
// Task 1 review M1 (carry 2l): the dot-product self-test is run-time evidence and depends on the CPU; this is the
// compile-time half. The SDK's canonical-NaN redirect (rex/ppc/dot_product.h, reached through the generated init
// header above) must be in effect in this translation unit, as in every generated one: the raw-product macro it
// defines exists, and simde_mm_dp_ps expands to the canonicalising call.
#ifndef REX_PPC_RAW_DOT_PRODUCT_PS
#error "the SDK's canonical-NaN dot-product redirect (rex/ppc/dot_product.h) is not in effect: netplay needs it"
#endif
#define DOA4_NP_STR2(x) #x
#define DOA4_NP_STR(x) DOA4_NP_STR2(x)
static_assert(std::string_view(DOA4_NP_STR(simde_mm_dp_ps(a, b, 0xFF))).find("CanonicalizeDotProductNaN") !=
                  std::string_view::npos,
              "simde_mm_dp_ps is not the SDK's canonical-NaN redirect here: netplay needs it");

extern "C" {
REX_EXTERN(__imp__sub_824F4498);
REX_EXTERN(__imp__sub_82792040);
REX_EXTERN(__imp__sub_82792038);
// SDK netplay diagnostics export (sdk-np1 src/audio/sdl/sdl_audio_driver.cpp)
__declspec(dllimport) void rex_audio_out_stats(uint64_t* silence_fills, uint32_t* queue_depth);
}

namespace doa4::np {
namespace {

constexpr uint32_t kDataLo = 0x82B70000;  // XEX .data/.bss (phase0_facts.md 10)
constexpr uint32_t kDataHi = 0x835B0000;  // rounded up to the 64 KB block
constexpr uint32_t kBlock = 0x10000;
constexpr uint32_t kNotConnected = 0x48F;  // ERROR_DEVICE_NOT_CONNECTED
constexpr uint32_t kMtState = 0x833F7600;  // DOA4_NP_FORCE_DESYNC flips a byte of this MT state (Task 10 switch)

enum class Mode { kOff, kRecord, kReplay, kOnline };

struct Job {
  enum Kind { kShot, kDump, kHeap } kind;
  uint32_t frame;
  std::vector<uint8_t> bytes;  // kDump, kHeap
  std::string index;           // kHeap: one line per region in bytes, "base size allocation_base allocation_size"
};

// One packet of the game thread's GekkoNet traffic (carry 2f): the ring is dumped on every reported hold and every
// rx silence of 50 ms or more.
struct PacketNote {
  bool tx = false;
  double t_us = 0;
  int32_t frame = 0;
  uint32_t size = 0;
  uint8_t head[16] = {};
};

struct State {
  Mode mode = Mode::kOff;
  Host host;
  std::filesystem::path dir;
  std::filesystem::path log_path;
  FILE* log = nullptr;
  std::mutex log_mu;

  // input
  InputQueue queue;
  Recording replay;
  FrameInput staged;
  FILE* rec = nullptr;
  uint64_t seed = 1;

  // frames
  uint32_t frame = 0;  // frames begun so far: the frame being staged is frame - 1
  uint32_t quit_frame = UINT32_MAX;
  bool quitting = false;
  std::vector<uint32_t> shot_frames;
  uint32_t shot_every = 0;
  std::vector<uint32_t> dump_frames;
  bool heap_dump = false;  // DOA4_NP_HEAPDUMP=1: each dump also writes the guest heaps' committed pages
  std::vector<uint32_t> gpu_trace_frames;  // DOA4_NP_GPUTRACE=f,f,...: a one-frame GPU trace at each frame (record and replay)

  // hashes
  std::vector<Region> regions;
  FILE* digest = nullptr;
  FILE* sweep = nullptr;
  FILE* counters = nullptr;
  FILE* fields = nullptr;  // DOA4_NP_TEST_FIELDS (online, test dir only)
  std::vector<std::pair<uint32_t, uint32_t>> field_ranges;
  std::vector<uint32_t> counter_row;
  uint32_t sweep_per_frame = 4;
  std::vector<uint8_t> scratch;
  // Task 12: the digest row and the sweep row are two members, filled every session frame (the online checksum folds
  // both); `sweep_first` is the sweep row's first block.
  std::vector<uint64_t> digest_row;
  std::vector<uint64_t> sweep_row;
  uint32_t sweep_first = 0;
  // Per sweep block k: its address range and the kSweepMasks inside it, built once in Start so that
  // hashing a block never allocates.
  std::vector<Region> block_regions;
  // Per sweep block: 1 once its first hash with SDK handle stash words zeroed was logged (sized in Start).
  std::vector<uint8_t> stash_logged;
  bool timing_logged = false;  // HoldFrameTiming's one log line

  // timing (QPC ticks)
  double qpc_us = 0;
  int64_t last_frame_qpc = 0;
  double sum_hook_us = 0, max_hook_us = 0, sum_hash_us = 0, max_hash_us = 0, sum_period_us = 0;
  double max_period_us = 0;
  double sum_det_us = 0, max_det_us = 0;
  double sum_net_us = 0, max_net_us = 0, sum_wait_us = 0, max_wait_us = 0, sum_pacer_us = 0, sum_ahead = 0;
  uint32_t window = 0;
  // audio diagnostics (read-only telemetry): a line per slow frame or audio dropout, capped
  bool adiag_init = false;
  uint64_t adiag_fills = 0;          // rex_audio_out_stats silence chunks at the last frame hook
  uint64_t adiag_window_fills = 0;   // in the current 600-frame window
  uint32_t adiag_window_min_depth = UINT32_MAX;
  double adiag_prev_hook_us = 0;     // the previous frame hook's own duration (t1 - t0)
  uint32_t adiag_lines = 0;

  // writer thread
  std::thread writer;
  std::mutex job_mu;
  std::condition_variable job_cv;
  std::deque<Job> jobs;
  bool stop = false;

  // ---- replay parity (R21) and the unlock ----
  bool unlock = false;                  // online, or a replay of a recording with unlock=1
  std::string guest_meta = "(none)";    // the guest text applied (newlines as ';'), "(none)" when none
  std::string unlock_meta = "(none)";   // "1" / "0" / "(none)"
  uint32_t unlocks_applied = 0;
  bool unlock_seen_logged = false;

  // ---- online ----
  handoff::Handoff ho;
  int slot = 0;
  // Lockstep port B3: the worker mode this process decided (det::WorkersMode, latched in StartOnline once CurrentMeta has decided),
  // mixed into every checksum handed to the other PC (exec::WithWorkerMode).
  int workers_mode = 0;
  bool local_script = false;
  std::unique_ptr<gekko::Session> gk;
  std::unique_ptr<exec::Executor> ex;
  std::unique_ptr<live::Session> live;
  std::atomic<live::Session*> live_ptr{nullptr};
  std::atomic<bool> ended{false};  // review M1: the game thread (EndOnline) and Shutdown both test-and-set it
  std::atomic<bool> running{false};      // the online session runs (until its end)
  std::atomic<int32_t> session_frame{-1};
  std::atomic<int64_t> last_hook_ms{0};  // steady ms of the last frame hook's start
  std::atomic<bool> in_hold{false};      // inside live::Session::Frame
  std::atomic<bool> refused{false};      // carry 2g: the peer answered as a lobby
  std::atomic<uint64_t> pending_peer_left{UINT64_MAX};  // (reason << 32) | frame, before the live session exists
  std::atomic<int32_t> pending_leave{INT32_MAX};
  FILE* events = nullptr;
  std::mutex events_mu;
  double unix_offset_ms = 0;  // unix ms = Now() / 1000 + offset
  uint64_t hold_begin_us = 0;
  std::atomic<bool> banner_shown{false};  // read by the UI thread (BannerWaiting)
  HANDLE timer = nullptr;      // a high-resolution waitable timer (CREATE_WAITABLE_TIMER_HIGH_RESOLUTION), game thread
  std::mutex result_mu;
  live::FrameResult last_result;
  std::mutex timing_mu;
  NetTiming timing;
  uint32_t mxcsr0 = 0;
  uint32_t mxcsr_logged = 0;
  double last_hook_end_us = 0;
  uint32_t away_logged = 0;
  std::atomic<uint32_t> gate_open_frames{0};  // frames entered in a round, read at the session's end (np_pair: 0 through a fight fails a mixed pair)
  std::atomic<uint32_t> gen_sync_frames{0}, gen_sync_locked{0};  // mixed session: boundaries made equal, and boundaries skipped because the generator's lock was held
  // the packet ring and the rx / tx silence watch (game thread)
  PacketNote ring[64];
  uint32_t ring_next = 0;
  double last_rx_us = 0, last_tx_us = 0;
  uint32_t silence_logs = 0, ring_dumps = 0;
  // the end and the threads of the online mode
  std::thread watch;
  std::thread restarter;
  std::mutex watch_mu;
  std::condition_variable watch_cv;
  bool watch_stop = false;

  // A game-requested exit() (HalReturnToFirmware, "return to the dashboard": sdk xboxkrnl_hal.cpp:34)
  // runs the static destructors without OnShutdown, so the writer may still be joinable here, and a
  // joinable std::thread's destructor calls std::terminate. Detach it: the process is going away.
  ~State() {
    if (writer.joinable()) writer.detach();
    if (watch.joinable()) watch.detach();
    if (restarter.joinable()) restarter.detach();
    live_ptr.store(nullptr);
    // never destroyed at exit: they would touch GekkoNet and the transport, both going away
    (void)live.release();
    (void)gk.release();
    (void)ex.release();
  }
};

State& S() {
  static State s;
  return s;
}

std::atomic<bool> g_active{false};
std::atomic<bool> g_switch_online{false};
std::atomic<bool> g_switch_test_dir{false};
std::mutex g_early_mu;
std::vector<std::string> g_early;  // EarlyLog lines, written into np_log.txt when it opens
std::string g_skipped;             // fix round M1: guest settings skipped as unregistered (comma list; meta key)

void Log(const std::string& line) {
  State& s = S();
  std::lock_guard lk(s.log_mu);
  if (s.log) {
    std::fprintf(s.log, "%s\n", line.c_str());
    std::fflush(s.log);
  }
  REXLOG_INFO("[doa4][NP] {}", line);
}

std::string Env(const char* name) {
  const char* v = std::getenv(name);
  return v ? std::string(v) : std::string();
}

// R22: a phase-0 test switch ("" in a session without a test dir).
std::string Switch(const char* name) {
  const char* v = TestSwitch(name);
  return v ? std::string(v) : std::string();
}

// A Task 10 test switch (read only with DOA4_NP_TEST_DIR set, R11), or a phase-0 one that also applies to a session.
std::string TestDirEnv(const char* name) { return g_switch_test_dir.load() ? Env(name) : std::string(); }

std::vector<uint32_t> FrameList(const std::string& text) {
  std::vector<uint32_t> out;
  std::stringstream ss(text);
  std::string item;
  while (std::getline(ss, item, ',')) {
    if (!item.empty()) out.push_back(uint32_t(std::strtoul(item.c_str(), nullptr, 10)));
  }
  std::sort(out.begin(), out.end());
  return out;
}

bool ReadFile(const std::filesystem::path& path, std::string* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::stringstream ss;
  ss << in.rdbuf();
  *out = ss.str();
  return true;
}

// A harness file read with FILE_SHARE_DELETE (carry 2j: a reader that holds a file open without it makes the
// writer's rename-over fail on Windows).
bool ReadShared(const std::filesystem::path& path, std::string* out) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  out->clear();
  char buf[65536];
  DWORD n = 0;
  bool ok = true;
  while ((ok = ::ReadFile(h, buf, sizeof buf, &n, nullptr) != FALSE) && n > 0) out->append(buf, n);
  CloseHandle(h);
  return ok;
}

// The exe and the runtime DLL beside it (XXH3), computed once: 0 when either cannot be read.
uint64_t ComputeBuildId(std::string* unreadable) {
  std::wstring path(32768, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
  const std::filesystem::path exe(path.substr(0, n));
  uint64_t h = 0;
  for (const std::filesystem::path& p : {exe, exe.parent_path() / "rexruntime.dll"}) {
    std::string bytes;
    if (!ReadFile(p, &bytes) || bytes.empty()) {
      *unreadable = p.string();
      return 0;
    }
    h = XXH3_64bits_withSeed(bytes.data(), bytes.size(), h);
  }
  return h == 0 ? 1 : h;  // (0 means unreadable)
}

struct BuildIdCache {
  std::once_flag once;
  uint64_t value = 0;
  std::string unreadable;
};
BuildIdCache& Bid() {
  static BuildIdCache c;
  return c;
}

// The build id as 16 hex digits: two PCs replay one recording only with the same build. A file that cannot be read
// makes the id "unreadable", which agrees with nothing (MetaMismatch), so a recording is never replayed on the
// strength of a hash of nothing.
std::string BuildId() {
  const uint64_t v = BuildIdValue();
  if (v == 0) {
    Log("build: " + Bid().unreadable + " cannot be read; build=unreadable (a recording made or replayed here is refused)");
    return "unreadable";
  }
  return fmt::format("{:016x}", v);
}

// default.xex of the game folder the session runs on (XXH3, 16 hex digits): two PCs replay one recording
// only on the same dump of the game. Unreadable (no folder, no file, an empty file) is "unreadable", as
// for the build.
std::string DataId(const std::filesystem::path& game_data_root) {
  const std::filesystem::path xex = game_data_root / doa4::gamefiles::kXexName;
  std::string bytes;
  if (game_data_root.empty() || !ReadFile(xex, &bytes) || bytes.empty()) {
    Log("game data: " + xex.string() + " cannot be read; data=unreadable (a recording made or replayed here is refused)");
    return "unreadable";
  }
  return fmt::format("{:016x}", XXH3_64bits(bytes.data(), bytes.size()));
}

// A guest settings text as one meta value: newlines written as ';'.
std::string GuestMeta(const std::string& text) {
  std::string out = text;
  std::replace(out.begin(), out.end(), '\n', ';');
  return out;
}

// The recording's meta text (np_core.h): what a replay must match to run at all. The tweaks patch the
// game's tables at boot (SetUpExtras, before this runs), so their state is part of the build. `extra` = the
// mode's guest / unlock keys (and the online session's informational key).
std::string CurrentMeta(const std::filesystem::path& game_data_root, uint32_t sweep_per_frame, const std::string& extra) {
  std::string tweaks;
  for (const auto& t : doa4::tweaks::AllTweaks()) {
    tweaks += fmt::format("{}{}={}", tweaks.empty() ? "" : ",", t.cvar, rex::cvar::Query<bool>(t.cvar) ? 1 : 0);
  }
  const std::string serial = Switch("DOA4_NP_SERIAL");
  return "build=" + BuildId() + "\ndata=" + DataId(game_data_root) + "\nfixes=" + det::FixSetName() +
         "\nserial=" + (serial.empty() ? std::string("default") : serial) + "\nworkers=" + det::WorkersMeta() + "\nsweep=" +
         std::to_string(sweep_per_frame) + "\ntweaks=" + tweaks + "\n" + extra;
}

// Reads and deletes a request file; false if it is not there.
bool Take(const char* name, std::string* text) {
  const std::filesystem::path p = S().dir / name;
  std::error_code ec;
  if (!std::filesystem::exists(p, ec)) return false;
  if (!ReadShared(p, text)) return false;
  std::filesystem::remove(p, ec);
  return true;
}

double Now(State& s) {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return double(t.QuadPart) * s.qpc_us;
}

int64_t SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int64_t UnixMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

void Enqueue(Job job) {
  State& s = S();
  {
    std::lock_guard lk(s.job_mu);
    s.jobs.push_back(std::move(job));
  }
  s.job_cv.notify_one();
}

// DOA4_NP_TEST_MIXED_OFF=sync,slot (test dir only): a mixed session without the generator's resync, or without the load slots' fix (doa4_costumes.h),
// so one build shows the failure beside its fix.
bool MixedOff(const char* what) { return TestDirEnv("DOA4_NP_TEST_MIXED_OFF").find(what) != std::string::npos; }

// DOA4_NP_POKE=<frame>:<addr>:set:<hex bytes>|add:<n>[;...] (a debug test switch: a record or replay run, or an
// online session with a test dir; never a session without one): at the
// frame boundary of <frame>, after hashing, write the bytes at the guest address, or add n to the big-endian u32 there.
// A perturbation probe: one side's guest memory is changed where the peers are known to differ; if guest code that
// feeds game state reads it, the digests or sweeps part later in the session.
void PokeAt(uint8_t* base, uint32_t f) {
  struct Poke {
    uint32_t frame, addr;
    bool add;
    uint32_t n;
    std::vector<uint8_t> bytes;
  };
  static const std::vector<Poke> pokes = [] {
    std::vector<Poke> out;
    std::stringstream ss(Switch("DOA4_NP_POKE"));
    std::string item;
    while (std::getline(ss, item, ';')) {
      std::stringstream is(item);
      std::string fr, ad, op, val;
      if (!std::getline(is, fr, ':') || !std::getline(is, ad, ':') || !std::getline(is, op, ':') ||
          !std::getline(is, val)) {
        continue;
      }
      Poke p{uint32_t(std::strtoul(fr.c_str(), nullptr, 10)), uint32_t(std::strtoul(ad.c_str(), nullptr, 16)),
             op == "add", 0, {}};
      if (p.add) {
        p.n = uint32_t(std::strtoul(val.c_str(), nullptr, 10));
      } else {
        for (size_t i = 0; i + 1 < val.size(); i += 2) {
          p.bytes.push_back(uint8_t(std::strtoul(val.substr(i, 2).c_str(), nullptr, 16)));
        }
      }
      out.push_back(std::move(p));
    }
    return out;
  }();
  for (const Poke& p : pokes) {
    if (p.frame != f) continue;
    uint8_t* q = base + p.addr;
    if (p.add) {
      uint32_t v = uint32_t(q[0]) << 24 | uint32_t(q[1]) << 16 | uint32_t(q[2]) << 8 | q[3];
      const uint32_t old = v;
      v += p.n;
      q[0] = uint8_t(v >> 24), q[1] = uint8_t(v >> 16), q[2] = uint8_t(v >> 8), q[3] = uint8_t(v);
      char line[96];
      std::snprintf(line, sizeof(line), "poke at frame %u: %08X %08X -> %08X", f, p.addr, old, v);
      Log(line);
    } else {
      std::memcpy(q, p.bytes.data(), p.bytes.size());
      char line[96];
      std::snprintf(line, sizeof(line), "poke at frame %u: %08X set %zu bytes", f, p.addr, p.bytes.size());
      Log(line);
    }
  }
}

// DOA4_NP_TEST_SET_CVAR=<frame>:<name>:<value> (test dir only): writes a cvar at the frame boundary, on this copy, the way the SDK's F4
// settings overlay does at any moment of a session. A stand-in for a player's key press, so a reader's latch can be shown to hold.
void SetCvarAt(uint32_t f) {
  static const std::string text = TestDirEnv("DOA4_NP_TEST_SET_CVAR");
  if (text.empty() || std::strtoul(text.c_str(), nullptr, 10) != f) return;
  const size_t a = text.find(':'), b = a == std::string::npos ? a : text.find(':', a + 1);
  if (b == std::string::npos) return;
  const std::string name = text.substr(a + 1, b - a - 1), value = text.substr(b + 1);
  const bool set = rex::cvar::SetFlagByName(name, value);
  Log("test: cvar " + name + " = " + value + " at frame " + std::to_string(f) + (set ? "" : ": refused"));
}

// DOA4_NP_HEAPDUMP=1 (a debug test switch): with each .data dump, a copy of every committed, readable page of
// the guest's two virtual heaps (00000000 4 KB pages, 40000000 64 KB pages: the game's allocations, its
// dispatcher objects and the thread stacks), taken on the game thread at the same point as the .data copy.
// Physical heaps (A0000000.., GPU-written) are left out. The index lists each region as
// "base size allocation_base allocation_size" (hex), in the order the bytes follow.
void EnqueueHeapDump(uint32_t f) {
  auto* ks = rex::system::kernel_state();
  rex::memory::Memory* memory = ks ? ks->memory() : nullptr;
  if (!memory) {
    Log("heap dump " + std::to_string(f) + ": no guest memory");
    return;
  }
  Job job{Job::kHeap, f, {}, {}};
  for (const uint32_t heap_base : {0x00000000u, 0x40000000u}) {
    rex::memory::BaseHeap* heap = memory->LookupHeap(heap_base == 0 ? 0x00010000u : heap_base);
    if (!heap) continue;
    const uint64_t end = uint64_t(heap->heap_base()) + heap->heap_size();
    uint64_t a = heap->heap_base();
    while (a < end) {
      rex::memory::HeapAllocationInfo info{};
      if (!heap->QueryRegionInfo(uint32_t(a), &info) || info.region_size == 0) {
        a += heap->page_size();
        continue;
      }
      if ((info.state & rex::memory::kMemoryAllocationCommit) && (info.protect & rex::memory::kMemoryProtectRead)) {
        const uint8_t* p = memory->TranslateVirtual<const uint8_t*>(uint32_t(a));
        job.bytes.insert(job.bytes.end(), p, p + info.region_size);
        char line[64];
        std::snprintf(line, sizeof(line), "%08X %08X %08X %08X\n", uint32_t(a), info.region_size,
                      info.allocation_base, info.allocation_size);
        job.index += line;
      }
      a += info.region_size;
    }
  }
  Enqueue(std::move(job));
}

void WriterLoop() {
  State& s = S();
  for (;;) {
    Job job;
    {
      std::unique_lock lk(s.job_mu);
      s.job_cv.wait(lk, [&] { return s.stop || !s.jobs.empty(); });
      if (s.jobs.empty()) return;
      job = std::move(s.jobs.front());
      s.jobs.pop_front();
    }
    if (job.kind == Job::kShot) {
      doa4::photo::Image image;
      if (!s.host.capture || !s.host.capture(&image)) {
        Log("shot " + std::to_string(job.frame) + ": no guest output yet");
        continue;
      }
      char name[32];
      std::snprintf(name, sizeof(name), "f%06u.png", job.frame);
      const std::string err = doa4::photo::WriteImage(image, s.dir / "shots" / name,
                                                      doa4::photo::FileType::kPng);
      Log("shot " + std::to_string(job.frame) + (err.empty() ? " saved" : ": " + err));
    } else if (job.kind == Job::kHeap) {
      char name[40];
      std::error_code ec;
      std::filesystem::create_directories(s.dir / "dumps", ec);
      std::snprintf(name, sizeof(name), "heap_%06u.bin", job.frame);
      std::ofstream out(s.dir / "dumps" / name, std::ios::binary);
      out.write(reinterpret_cast<const char*>(job.bytes.data()), std::streamsize(job.bytes.size()));
      std::snprintf(name, sizeof(name), "heap_%06u.txt", job.frame);
      std::ofstream idx(s.dir / "dumps" / name, std::ios::binary);
      idx << job.index;
      Log("heap dump " + std::to_string(job.frame) + " (" + std::to_string(job.bytes.size()) + " bytes)" +
          (out && idx ? " saved" : " FAILED"));
    } else {
      char name[40];
      std::snprintf(name, sizeof(name), "data_%06u.bin", job.frame);
      std::error_code ec;
      std::filesystem::create_directories(s.dir / "dumps", ec);
      std::ofstream out(s.dir / "dumps" / name, std::ios::binary);
      out.write(reinterpret_cast<const char*>(job.bytes.data()), std::streamsize(job.bytes.size()));
      Log("dump " + std::to_string(job.frame) + (out ? " saved" : " FAILED"));
    }
  }
}

void CloseFiles(State& s) {
  if (s.rec) std::fclose(s.rec), s.rec = nullptr;
  if (s.digest) std::fclose(s.digest), s.digest = nullptr;
  if (s.sweep) std::fclose(s.sweep), s.sweep = nullptr;
  if (s.counters) std::fclose(s.counters), s.counters = nullptr;
  if (s.fields) std::fclose(s.fields), s.fields = nullptr;
}

// Ends the session: closes the recording and the hash files, switches the determinism layer off and
// (ask_host) asks the host to quit. Callers: OnFrame's replay-end check and quit-frame check (the game's
// main thread; they ask the host) and Shutdown (the host is already shutting down: it does not).
void Quit(State& s, const std::string& why, bool ask_host = true) {
  if (s.quitting) return;
  s.quitting = true;
  Log(std::string("quit at frame ") + std::to_string(s.frame ? s.frame - 1 : 0) + ": " + why);
  CloseFiles(s);
  det::Stop();
  g_active.store(false, std::memory_order_release);  // the hooks pass through from here on
#ifdef DOA4_PGO_DUMP
  // PGO (docs/PGO.md), instrumented build only: the shutdown watchdog ends the process with TerminateProcess, so the
  // profile runtime's atexit writer never runs. Write the exe's profile here, and rexruntime.dll's through the dump
  // function that build exports (-Wl,/export:__llvm_profile_dump on its DLL links). tools/pgo_recipe.py refuses a
  // training run without the line 'pgo dump: exe 0, rexruntime.dll 0'. Without the define this block does not exist
  // (its lines still count, so __LINE__ in the SDK's log macros is the physical line in every build).
  {
    const int exe_rc = __llvm_profile_dump();
    int dll_rc = -100;
    if (HMODULE dll = GetModuleHandleW(L"rexruntime.dll")) {
      if (auto dump = reinterpret_cast<int (*)(void)>(GetProcAddress(dll, "__llvm_profile_dump"))) dll_rc = dump();
      else dll_rc = -101;
    }
    Log("pgo dump: exe " + std::to_string(exe_rc) + ", rexruntime.dll " + std::to_string(dll_rc));
  }
#endif
  if (ask_host && s.host.quit) s.host.quit();
}

void PollRequests(State& s, uint32_t f) {
  std::string text;
  if (Take("np_pad.on", &text)) {
    if (s.mode != Mode::kRecord) {
      Log("np_pad.on ignored: not recording");
    } else {
      Script script;
      std::string error;
      if (ParseScript(text, &script, &error)) {
        const uint32_t start = s.queue.Append(script, f);
        Log("np_pad.on: " + std::to_string(script.frames.size()) + " frames from frame " +
            std::to_string(start));
      } else {
        Log("np_pad.on: " + error);
      }
    }
  }
  if (Take("np_shot.on", &text)) Enqueue({Job::kShot, f, {}});
  if (Take("np_ctl.on", &text)) {
    // Not Quit() here: PollRequests runs after this frame's digest row is written but before its
    // input is recorded, and Quit() closes the recording. The run ends at step 3 of OnFrame like a
    // quit frame, so the recording and its digest have the same length and its replay matches.
    if (s.mode == Mode::kOnline) {
      if (text.rfind("leave", 0) == 0) {  // this side leaves at the next frame (both sides end at that frame)
        if (live::Session* l = s.live_ptr.load()) l->Leave(int32_t(f) + 1);
        Log("np_ctl.on: leave at frame " + std::to_string(f + 1));
      }
      if (text.rfind("shot", 0) == 0) Enqueue({Job::kShot, f, {}});
    } else if (text.rfind("quit", 0) == 0) {
      s.quit_frame = std::min(s.quit_frame, f);
    }
    if (text.rfind("dump", 0) == 0) s.dump_frames.insert(s.dump_frames.begin(), f);
  }
}

// The rows of the state entering frame f: digest_row, sweep_row (and sweep_first), counter_row. Always computed
// (Task 12: the online checksum folds the digest and sweep rows every frame).
void HashRows(State& s, uint8_t* base, uint32_t f) {
  s.digest_row.assign(s.regions.size(), 0);
  for (size_t i = 0; i < s.regions.size(); ++i) {
    const Region& r = s.regions[i];
    if (r.masks.empty() && !r.gate_address) {
      s.digest_row[i] = XXH3_64bits(base + r.address, r.length);
    } else {
      RegionCopy(r, base, &s.scratch);
      s.digest_row[i] = XXH3_64bits(s.scratch.data(), s.scratch.size());
    }
  }
  const uint32_t nblocks = (kDataHi - kDataLo) / kBlock;
  s.sweep_first = SweepFirst(f, s.sweep_per_frame, nblocks);
  s.sweep_row.assign(s.sweep_per_frame, 0);
  for (uint32_t i = 0; i < s.sweep_per_frame; ++i) {
    const uint32_t k = (s.sweep_first + i) % nblocks;
    const uint32_t lo = kDataLo + k * kBlock;
    const Region& r = s.block_regions[k];
    // The SDK's handle stash words (np_core.h kStashSignature) are hashed as zero; the word before the block is
    // read only inside .data (block 0 has no `before`).
    const uint8_t* before = lo > kDataLo ? base + lo - 4 : nullptr;
    if (r.masks.empty() && !HasStashWords(base + lo, kBlock, before)) {
      s.sweep_row[i] = XXH3_64bits(base + lo, kBlock);
    } else {
      const uint32_t stash = SweepBlockCopy(r, base + lo, before, &s.scratch);
      s.sweep_row[i] = XXH3_64bits(s.scratch.data(), s.scratch.size());
      if (stash && k < s.stash_logged.size() && !s.stash_logged[k]) {
        s.stash_logged[k] = 1;
        char line[128];
        std::snprintf(line, sizeof(line), "sweep: block %08X: %u SDK handle stash words hashed as zero (frame %u)", lo,
                      stash, f);
        Log(line);
      }
    }
  }
  det::CounterValues(&s.counter_row);
}

// DOA4_NP_TEST_FIELDS=<addr>:<len>[,...] (hex, test dir only): every session frame, the raw bytes of these guest ranges, into
// fields.d4f (np_core.h EncodeFieldsHeader). A digest holds hashes; this holds values, so two peers can be compared field by
// field on every frame. Read after HashRows: the state entering f, as the digest row of f is.
void OpenFieldLog(State& s, const std::string& text) {
  std::string error;
  s.field_ranges = ParseFieldRanges(text, &error);
  if (!error.empty()) Log("DOA4_NP_TEST_FIELDS: " + error);
  if (s.field_ranges.empty()) return;
  s.fields = _wfopen((s.dir / "fields.d4f").wstring().c_str(), L"wb");
  if (!s.fields) {
    Log("DOA4_NP_TEST_FIELDS: fields.d4f cannot be opened");
    return;
  }
  std::setvbuf(s.fields, nullptr, _IOFBF, 1 << 20);
  const std::string head = EncodeFieldsHeader(s.field_ranges);
  std::fwrite(head.data(), 1, head.size(), s.fields);
  Log("field log on: " + std::to_string(s.field_ranges.size()) + " ranges");
}

void WriteFieldRow(State& s, uint8_t* base, uint32_t f) {
  if (!s.fields) return;
  const uint32_t head[2] = {f, 0};
  std::fwrite(head, sizeof(head), 1, s.fields);
  for (const auto& [address, length] : s.field_ranges) std::fwrite(base + address, 1, length, s.fields);
}

// Writes the rows HashRows computed for frame f into the files that are open.
void WriteRows(State& s, uint32_t f) {
  if (s.digest) {
    const uint32_t head[2] = {f, 0};
    std::fwrite(head, sizeof(head), 1, s.digest);
    std::fwrite(s.digest_row.data(), sizeof(uint64_t), s.digest_row.size(), s.digest);
  }
  if (s.sweep) {
    const uint32_t head[2] = {f, s.sweep_first};
    std::fwrite(head, sizeof(head), 1, s.sweep);
    std::fwrite(s.sweep_row.data(), sizeof(uint64_t), s.sweep_row.size(), s.sweep);
  }
  if (s.counters) {
    const std::string rec = EncodeCountersFrame(f, s.counter_row);
    std::fwrite(rec.data(), 1, rec.size(), s.counters);
  }
  if ((f % 60) == 0) {
    if (s.digest) std::fflush(s.digest);
    if (s.sweep) std::fflush(s.sweep);
    if (s.counters) std::fflush(s.counters);
    if (s.rec) std::fflush(s.rec);
  }
}

// sub_824F4498 (the frame function; its pre-wrap is the frame hook) measures the GPU's last frame from
// timestamp ring 2 of the graphics object 0x83579C28 (sub_82765EF8: end - start of the newest complete
// slot pair; the slots are stored by the GPU-interrupt callback sub_82765540 on the host's GPU
// interrupt thread, so the frame they read is host-timed) and stores it into 0x831008E8 as percent of a
// 59.94 Hz frame (100 * ticks / (KeQueryPerformanceFrequency * 0x822BC600)), and 0x822BC828 / that,
// capped at 0x82166944 (60), into 0x831008E4. The game reads 0x831008E8 in sub_826BF030 (compared with
// 0x8204FEF8 and a threshold table: a flag at +48 of its object) and sub_8271B318 (compared with the
// thresholds at 0x8215E740..0x8215E748: which of r5 = 4..7 it passes on). In a session both words
// hold what a 60 fps frame gives: the game's own arithmetic on one frame of the virtual timebase
// (kTimebaseHz / 60 ticks), with the constants read from the image - 99.9 (0x42C7CCC7) and 60, the
// values the replays showed whenever the measured slot pair was exactly one virtual frame apart.
void HoldFrameTiming(uint8_t* base) {
  State& s = S();
  const float period = rex::memory::load_and_swap<float>(base + 0x822BC600);
  const float percent = rex::memory::load_and_swap<float>(base + 0x8204FEF8);
  const float fps_num = rex::memory::load_and_swap<float>(base + 0x822BC828);
  const float fps_cap = rex::memory::load_and_swap<float>(base + 0x82166944);
  const float measure = float(kTimebaseHz / 60) / (float(kTimebaseHz) * period);  // sub_82765EF8
  const float gpu = measure * percent;                                              // sub_824F4498
  float fps = fps_num / gpu;
  if (fps > fps_cap) fps = fps_cap;
  rex::memory::store_and_swap<float>(base + 0x831008E8, gpu);
  rex::memory::store_and_swap<float>(base + 0x831008E4, fps);
  if (!s.timing_logged) {
    s.timing_logged = true;
    uint32_t bits;
    std::memcpy(&bits, &gpu, 4);
    char line[160];
    std::snprintf(line, sizeof(line), "frame timing held: 0x831008E8 = %.6g (%08X), 0x831008E4 = %.6g", gpu, bits,
                  fps);
    Log(line);
  }
}

// Step (3) of the frame hook: unlock everything for the profile the game has loaded, every frame (a later reload of the
// save would otherwise take it back). FindProfile is false until the save has been read. The save is the session's own copy
// (<user data>/netplay/session, filled from the host's files), never the player's. The costume counts go to the TABLE's
// maximum (CostumeMax::kTable), suits included, not to each girl's own as the player's Unlock all does: in a session the
// select screen's count copy is not raised and the game's "her count >= her maximum" test is not replaced (doa4_suits_hooks.cpp
// CountCopyOffline), so the suits are offered, and an award or Story clear adds no count, only because the count is the table's.
void UnlockStep(State& s, uint32_t f) {
  if (!s.unlock || !s.host.guest) return;
  const doa4::GuestBytes& g = *s.host.guest;
  // A save written while a costume tweak was on, with the tweak off now: FindProfile refuses it, and this step would
  // never unlock anything. Both players hold the host's save and settings and build the same tables (from the picks when a
  // session has suits: rules::SuitSessionOf), and this runs at the same frame on both.
  if (const std::optional<uint32_t> loaded = doa4::unlocks::FindLoadedRecord(g)) {
    doa4::unlocks::ClampCostumeCounts(g, *loaded);
  }
  const std::optional<uint32_t> p = doa4::unlocks::FindProfile(g);
  if (!p) return;
  if (doa4::unlocks::IsUnlocked(g, *p, doa4::unlocks::Unlock::kEverything, doa4::unlocks::CostumeMax::kTable)) {
    if (!s.unlock_seen_logged) {  // once: the evidence that the step ran on a save that needed nothing
      s.unlock_seen_logged = true;
      Log("unlock: profile found at frame " + std::to_string(f) + ", everything already unlocked");
    }
    return;
  }
  const doa4::unlocks::UnlockResult r = doa4::unlocks::ApplyUnlock(g, *p, doa4::unlocks::Unlock::kEverything,
                                                                           doa4::unlocks::CostumeMax::kTable);
  ++s.unlocks_applied;
  char line[160];
  std::snprintf(line, sizeof line, "unlock: everything (table maximum) at frame %u (characters %d, costumes %d, voices %d, stages %d)", f,
                r.characters, r.costumes, r.voices, r.stages);
  Log(line);
  // The counts this frame wrote (the table's maxima), in the log of each peer, so two logs can be compared at this frame (a frame-0 equal dump does
  // not reach this write, and the profile is outside .data).
  std::string counts = "unlock: counts at frame " + std::to_string(f) + ":";
  for (int i = 0; i < doa4::unlocks::kCharacterCount; ++i) {
    counts += " " + std::to_string(g.Read(*p + doa4::unlocks::kCostumeCount + uint32_t(i)));
  }
  Log(counts);
}

// ---- online ----
// (EndText, TerminalReason and LeaveReasonFor live in np_live since lockstep port B3, where a host test reaches them.)

void Event(State& s, int64_t unix_ms, const std::string& text) {
  std::lock_guard lk(s.events_mu);
  if (!s.events) return;
  std::fprintf(s.events, "%lld %s\n", static_cast<long long>(unix_ms), text.c_str());
  std::fflush(s.events);
}

int64_t UnixFromUs(State& s, uint64_t at_us) { return int64_t(double(at_us) / 1000.0 + s.unix_offset_ms); }

void NotePacket(State& s, bool tx, uint32_t size, const uint8_t* bytes) {
  PacketNote& n = s.ring[s.ring_next++ % 64];
  n.tx = tx;
  n.t_us = Now(s);
  n.frame = s.session_frame.load(std::memory_order_relaxed);
  n.size = size;
  std::memset(n.head, 0, sizeof n.head);
  std::memcpy(n.head, bytes, std::min<size_t>(size, sizeof n.head));
}

void DumpRing(State& s, const std::string& why) {
  if (s.ring_dumps >= 50) return;  // a bounded log
  ++s.ring_dumps;
  const double now = Now(s);
  const uint32_t n = std::min<uint32_t>(s.ring_next, 64);
  Log("packet ring (" + why + "): the last " + std::to_string(n) + " GekkoNet packets, oldest first");
  for (uint32_t i = 0; i < n; ++i) {
    const PacketNote& p = s.ring[(s.ring_next - n + i) % 64];
    char line[200];
    int k = std::snprintf(line, sizeof line, "  %s %7.1f ms ago frame %d %u B:", p.tx ? "tx" : "rx",
                          (now - p.t_us) / 1000.0, int(p.frame), unsigned(p.size));
    for (uint32_t b = 0; b < std::min<uint32_t>(p.size, 16) && k < int(sizeof line) - 4; ++b) {
      k += std::snprintf(line + k, sizeof line - k, " %02X", p.head[b]);
    }
    Log(line);
  }
}

void OnLiveEvent(live::Event e, int32_t frame, uint64_t at_us) {
  State& s = S();
  switch (e) {
    case live::Event::kHoldBegin:
      s.hold_begin_us = at_us;
      Event(s, UnixFromUs(s, at_us), "hold begin frame " + std::to_string(frame));
      DumpRing(s, "hold at frame " + std::to_string(frame));
      break;
    case live::Event::kBannerWaiting:
      s.banner_shown = true;
      Event(s, UnixFromUs(s, at_us), "banner waiting");
      if (s.host.overlay_changed) s.host.overlay_changed();
      break;
    case live::Event::kHoldEnd: {
      const uint64_t n = (at_us - s.hold_begin_us) / 1000;
      Event(s, UnixFromUs(s, at_us), "hold end frame " + std::to_string(frame) + " after " + std::to_string(n) + " ms");
      // cleared first: the overlay update is posted to the UI thread and must see the banner gone
      if (s.banner_shown.exchange(false) && s.host.overlay_changed) s.host.overlay_changed();
      break;
    }
    case live::Event::kEnd: break;  // written by EndOnline with the reason
  }
}

// carry 2e: GekkoNet's network stats (with units) and the transport's counters.
void LogNetStats(State& s, const std::string& when) {
  std::string line = "net stats " + when + ":";
  if (s.gk) {
    const gekko::NetStats st = s.gk->Stats();
    char b[160];
    std::snprintf(b, sizeof b, " ping %.1f ms, jitter %.1f ms, sent %.2f kb/s, received %.2f kb/s;", st.ping_ms,
                  st.jitter_ms, st.kb_sent, st.kb_received);
    line += b;
  }
  if (net::Transport* t = s.host.transport ? s.host.transport() : nullptr) {
    const net::Stats ts = t->stats();
    uint32_t dropped = 0;
    std::string reasons;
    for (size_t r = 0; r < size_t(wire::Drop::kCount); ++r) {
      dropped += ts.dropped[r];
      if (ts.dropped[r]) reasons += " " + std::to_string(r) + ":" + std::to_string(ts.dropped[r]);
    }
    line += " transport discards " + std::to_string(dropped) + (reasons.empty() ? "" : " (by reason" + reasons + ")") +
            ", queue_full " + std::to_string(ts.queue_full) + ", wrong_thread " + std::to_string(ts.wrong_thread) +
            ", gekko_early " + std::to_string(ts.gekko_early) + ", sim dropped " + std::to_string(ts.sim_dropped) +
            " delayed " + std::to_string(ts.sim_delayed) + " drop hits " + std::to_string(ts.sim_drop_hits);
  }
  if (s.gk) line += ", sync responses dropped " + std::to_string(s.gk->sync_responses_dropped());
  Log(line);
}

// The end of an online session (game thread, or Abort before the first frame): the terminal lines, the Leave, the
// det layer off, the overlay, and the offline relaunch after 5 s (8 s for a desync, R16), or later while the session
// lobby keeps the Leave for a peer it has not seen (the frame-0 Leave fix; 10 s after the end at most).
void LogGeneratorSync(State& s) {
  if (s.gen_sync_frames.load() || s.gen_sync_locked.load()) Log("scene generator made equal on " + std::to_string(s.gen_sync_frames.load()) + " frames, its lock held on " + std::to_string(s.gen_sync_locked.load()));
}

void EndOnline(State& s, const live::FrameResult& r, bool at_hook) {
  if (s.ended.exchange(true)) return;
  s.running.store(false);
  const bool refused = s.refused.load();
  const std::string reason = live::TerminalReason(r, refused);
  const int32_t f = r.end_frame;
  if (!r.why.empty()) Log("session end: " + std::string(live::EndText(r.end)) + " (" + r.why + ")");
  const uint32_t handed = s.ex ? s.ex->saves_filled() : 0;
  if (at_hook) LogNetStats(s, "at the end");
  Log("session ended at frame " + std::to_string(f) + ": " + reason);
  Log("checksums handed to GekkoNet: " + std::to_string(handed));
  LogGeneratorSync(s);
  Log("fight gate open on " + std::to_string(s.gate_open_frames.load()) + " frames");
  Event(s, UnixMs(), "session ended at frame " + std::to_string(f) + ": " + reason);
  if (r.end == live::End::kDesync) Log("desync: " + r.why + " (a dump of .data was queued)");
  // the Leave to the peer (lobby channel, sent 3 times by the lobby); on a desync too (carry 2i: a lossy link can drop
  // GekkoNet's one checksum message)
  // Task 15 G1: a desync's Leave carries the DESYNC frame (wire.h Leave: for kDesync the frame is the desync frame), so
  // the other side, which ends on it as a desync too, names the same frame
  // Round 2 F5 (review I1): a refused end (the hand-off's peer answered as a lobby; WatchLoop ends it as kPeerLeft) sends
  // Leave(0, kInternal) like any other end, so the other game's session process, if it binds late, still ends with it
  // (the lobby keeps it for the unseen peer); a kPeerLeft end from the peer's own Leave or Bye still sends none.
  if (s.host.send_leave && refused && r.end == live::End::kPeerLeft)
    s.host.send_leave(0, wire::LeaveReason::kInternal);
  else if (s.host.send_leave && r.end != live::End::kPeerLeft)
    s.host.send_leave(r.end == live::End::kDesync && r.desync_frame >= 0 ? r.desync_frame : f, live::LeaveReasonFor(r.end));
  {
    std::lock_guard lk(s.result_mu);
    s.last_result = r;
  }
  if (s.live) s.live->Close();  // carry 2i: Executor::DropPending, then gekko Destroy
  CloseFiles(s);
  {
    std::lock_guard lk(s.events_mu);
    if (s.events) std::fclose(s.events), s.events = nullptr;
  }
  det::Stop();
  g_active.store(false, std::memory_order_release);
  s.quitting = true;
  if (s.host.overlay_changed) s.host.overlay_changed();
  const int delay_ms = int(r.end == live::End::kDesync ? live::kRestartDesyncMs : live::kRestartMs);
  Log("offline restart in " + std::to_string(delay_ms / 1000) + " s");
  const live::End end_kind = r.end;
  const auto ended_at = std::chrono::steady_clock::now();
  s.restarter = std::thread([delay_ms, end_kind, ended_at] {
    State& st = S();
    std::unique_lock lk(st.watch_mu);
    if (st.watch_cv.wait_for(lk, std::chrono::milliseconds(delay_ms), [&] { return st.watch_stop; })) return;
    // The frame-0 Leave fix: a Leave the session lobby still keeps for a peer it has not seen holds the relaunch on,
    // polled every 100 ms, to 10 s after the end at most (live::RestartReady); the lobby is asked without watch_mu held.
    bool waited = false;
    uint32_t since = 0;
    for (;;) {
      lk.unlock();
      since = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - ended_at).count());
      const bool ready = live::RestartReady(end_kind, since, st.host.leave_kept && st.host.leave_kept());
      lk.lock();
      if (ready) {  // round 2 F9 (review M3): a stop asked for during the last poll wins over the relaunch
        if (st.watch_stop) return;
        break;
      }
      waited = true;
      if (st.watch_cv.wait_for(lk, std::chrono::milliseconds(100), [&] { return st.watch_stop; })) return;
    }
    lk.unlock();
    if (waited) Log("offline restart waited " + std::to_string(since - uint32_t(delay_ms)) + " ms for the Leave");
    Log("offline restart");
    if (st.host.restart) st.host.restart(false);
  });
}

// The hang watch (one line when no frame hook ran for 30 s while the session runs) and the session_refused poll
// (carry 2g).
void WatchLoop() {
  State& s = S();
  bool hang_logged = false;
  std::unique_lock lk(s.watch_mu);
  while (!s.watch_cv.wait_for(lk, std::chrono::milliseconds(250), [&] { return s.watch_stop; })) {
    lk.unlock();
    if (s.running.load()) {
      if (!s.refused.load() && s.host.session_refused && s.host.session_refused()) {
        s.refused.store(true);
        Log("the other player's game answered as a lobby: it did not start the session (ending at once)");
        s.pending_peer_left.store(uint64_t(uint8_t(wire::LeaveReason::kInternal)) << 32 | 0u);
        if (live::Session* l = s.live_ptr.load()) l->PeerLeft(0, wire::LeaveReason::kInternal);
      }
      const int64_t last = s.last_hook_ms.load();
      if (!hang_logged && last && SteadyMs() - last > 30000) {
        hang_logged = true;
        Log("hang watch: no frame for 30 s (last frame " + std::to_string(s.session_frame.load()) + ", " +
            (s.in_hold.load() ? "in a hold" : "in the game") + ")");
      }
    }
    lk.lock();
  }
}

bool CreateLive(State& s) {
  net::Transport* t = s.host.transport ? s.host.transport() : nullptr;
  if (!t) {
    Log("WARN session: no transport at the first frame (the session lobby did not start)");
    return false;
  }
  s.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  if (!s.timer) {
    Log("high-resolution waitable timer unavailable (Windows error " + std::to_string(GetLastError()) +
        "); a plain waitable timer is used");
    s.timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
  }
  s.gk = std::make_unique<gekko::Session>();
  s.ex = std::make_unique<exec::Executor>(2, [](int32_t, const FrameInput& input) {
    State& st = S();
    if (st.rec) {  // rec.d4r = the confirmed-input tap
      const std::string bytes = EncodeRecFrame(input);
      std::fwrite(bytes.data(), 1, bytes.size(), st.rec);
    }
  });
  gekko::Config gc;
  gc.num_players = 2;
  gc.local_slot = s.slot;
  gc.delay = s.ho.delay;
  const bool created = s.gk->Create(
      gc,
      [t](std::span<const uint8_t> payload) {
        State& st = S();
        const double now = Now(st);
        if (st.last_tx_us && now - st.last_tx_us >= 50000 && st.silence_logs < 100) {
          ++st.silence_logs;
          char line[96];
          std::snprintf(line, sizeof line, "tx silence %.1f ms before frame %d", (now - st.last_tx_us) / 1000.0,
                        int(st.session_frame.load()));
          Log(line);
        }
        st.last_tx_us = now;
        NotePacket(st, true, uint32_t(payload.size()), payload.data());
        t->PushGekko(std::vector<uint8_t>(payload.begin(), payload.end()));
      },
      [t](std::vector<uint8_t>* payload) {
        if (!t->PopGekko(payload)) return false;
        State& st = S();
        const double now = Now(st);
        if (st.last_rx_us && now - st.last_rx_us >= 50000) {
          if (st.silence_logs < 100) {
            ++st.silence_logs;
            char line[96];
            std::snprintf(line, sizeof line, "rx silence %.1f ms before frame %d", (now - st.last_rx_us) / 1000.0,
                          int(st.session_frame.load()));
            Log(line);
          }
          DumpRing(st, "rx silence");
        }
        st.last_rx_us = now;
        NotePacket(st, false, uint32_t(payload->size()), payload->data());
        return true;
      });
  if (!created) {
    Log("WARN session: GekkoNet session could not be created");
    return false;
  }
  HANDLE arrived = t->gekko_arrived();
  live::Clock clock;
  clock.now_us = [] { return uint64_t(Now(S())); };
  clock.wait_packet = [arrived](uint32_t max_ms) {
    State& st = S();
    LARGE_INTEGER due;
    due.QuadPart = -int64_t(max_ms) * 10000;
    SetWaitableTimer(st.timer, &due, 0, nullptr, nullptr, FALSE);
    HANDLE hs[2] = {arrived, st.timer};
    if (arrived) {
      WaitForMultipleObjects(2, hs, FALSE, max_ms + 100);
    } else {
      WaitForSingleObject(st.timer, max_ms + 100);
    }
    CancelWaitableTimer(st.timer);
  };
  clock.sleep_precise = [](uint32_t us) {
    State& st = S();
    LARGE_INTEGER due;
    due.QuadPart = -int64_t(us) * 10;
    SetWaitableTimer(st.timer, &due, 0, nullptr, nullptr, FALSE);
    WaitForSingleObject(st.timer, us / 1000 + 100);
  };
  live::Hooks hooks;
  hooks.on_event = OnLiveEvent;
  s.live = std::make_unique<live::Session>(s.gk.get(), s.ex.get(), clock, live::Limits{}, hooks);
  s.live_ptr.store(s.live.get());
  // what arrived before the session existed (the stores come first on the other threads, then their live_ptr read)
  const uint64_t pl = s.pending_peer_left.load();
  if (pl != UINT64_MAX) s.live->PeerLeft(int32_t(uint32_t(pl)), wire::LeaveReason(uint8_t(pl >> 32)));
  const int32_t lv = s.pending_leave.load();
  if (lv != INT32_MAX) s.live->Leave(lv);
  Log("GekkoNet session created at the first frame hook: slot " + std::to_string(s.slot) + ", delay " +
      std::to_string(s.ho.delay));
  return true;
}

// Test switch DOA4_NP_FORCE_STASH=<hex address>[,<hex address>...] (debug 82B70000): at frame 0, before the state
// entering it is hashed, the SDK makes its host object for each guest dispatcher header named, through
// KeResetEvent on that header (the event is unsignalled, so the only guest-memory change is the SDK's handle stash
// over the header's wait-list words). It stands in for a boot-time contention on a critical section, whose waiter
// stashes the same way (RtlEnterCriticalSection -> KeWaitForSingleObject -> XObject::GetNativeObject).
void ForceStash(PPCContext& ctx, uint8_t* base) {
  std::stringstream in(TestDirEnv("DOA4_NP_FORCE_STASH"));
  std::string item;
  while (std::getline(in, item, ',')) {
    const uint32_t a = uint32_t(std::strtoul(item.c_str(), nullptr, 16));
    if (a == 0) continue;
    const uint64_t r3 = ctx.r3.u64;
    ctx.r3.u64 = a;
    __imp__KeResetEvent(ctx, base);
    ctx.r3.u64 = r3;
    const uint8_t* w = base + a + 8;
    char line[128];
    std::snprintf(line, sizeof line, "forced stash: header %08X wait-list words now %02X%02X%02X%02X %02X%02X%02X%02X",
                  a, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    Log(line);
  }
}

// Lockstep port B3 (design section 6): worker mode 4's end request, read at the frame hook. A request found here ends the online
// session before this frame's checksum or input is handed over (EndOnline: "session end: the worker order could not be kept
// (<cause>)", "session ended at frame <f>: worker order", the Leave with reason 4, the offline relaunch after 5 s; no dump).
bool EndOnWorkerRequest(State& s, uint32_t f) {
  std::string cause;
  if (!det::EndRequested(&cause)) return false;
  live::FrameResult r;
  r.end = live::End::kWorkerOrder;
  r.end_frame = int32_t(f);
  r.why = cause.empty() ? std::string("no cause given") : cause;  // never empty: the "session end:" line names the cause
  EndOnline(s, r, true);
  return true;
}

// The title mask (np_title_mask.h): the latch, armed at frame 0 and stepped once a frame by the frame hook
// (TitleMaskFrame) from the draws the sprite hook notes (NoteTitleMaskSprite), and the joiner's filter, applied to the
// joiner's pad in OnFrameOnline. The sprite hook and the
// frame hook are both guest main-thread work; the lock keeps a call from another thread from tearing the state.
// The edge lines are written in every np session (record, replay, live), from guest draws, so both sides of a pair
// write the same lines at the same frames; the replaced-input lines only on a live session's joiner.
std::mutex g_title_mask_mu;
title_mask::TitleMask g_title_mask;
title_mask::JoinerFilter g_joiner_filter;
uint32_t g_title_mask_armed_at = 0;  // the frame of the last arm edge

std::string Hex(uint32_t v, int digits) {
  char text[16];
  std::snprintf(text, sizeof text, "%0*X", digits, unsigned(v));
  return text;
}

// The caller holds g_title_mask_mu.
void LogTitleMaskEdge(title_mask::Edge e, uint32_t frame, uint32_t sprite) {
  const std::string at = "title mask: frame " + std::to_string(frame) + ": ";
  switch (e) {
    case title_mask::Edge::kNone:
      return;
    case title_mask::Edge::kArmedSessionStart:
      g_title_mask_armed_at = frame;
      Log(at + "armed (session start)");
      return;
    case title_mask::Edge::kArmedTitleLogo:
      g_title_mask_armed_at = frame;
      Log(at + "armed (title logo 0x30000 drawn)");
      return;
    case title_mask::Edge::kOff: {
      Log(at + "off (Mode Select reached: item caption 0x" + Hex(sprite, 5) + " drawn)");
      const uint32_t replaced = g_joiner_filter.TakeReplacedCount();
      if (S().mode == Mode::kOnline && S().slot != 0)
        Log(at + "the joiner's input was replaced on " + std::to_string(replaced) +
            " frames of the armed period that began at frame " + std::to_string(g_title_mask_armed_at));
      return;
    }
  }
}

// The frame hook, at the start of frame f, before f's input: frame 0 arms (session start); every later frame applies the
// draws of frame f - 1 (np_title_mask.h EndFrame) and logs an edge with that frame's number.
void TitleMaskFrame(uint32_t f) {
  std::lock_guard lk(g_title_mask_mu);
  if (f == 0) {
    g_title_mask.EndFrame();  // nothing is drawn before frame 0's hook; forget it if anything was
    LogTitleMaskEdge(g_title_mask.OnSessionStart(), f, 0);
    return;
  }
  const title_mask::Edge e = g_title_mask.EndFrame();
  LogTitleMaskEdge(e, f - 1, g_title_mask.LastMenuSprite());
}

// The frame's local pad on a live session's side: the joiner's is sent as nothing pressed while the latch is armed, and
// a button held from under the mask stays released until let go once. The host's goes through unchanged.
Pad TitleMaskLocalPad(const State& s, uint32_t f, const Pad& local) {
  std::lock_guard lk(g_title_mask_mu);
  const bool mask = title_mask::MaskLocalInput(s.slot != 0, s.mode == Mode::kOnline, g_title_mask.Armed());
  const title_mask::JoinerFilter::Out out = g_joiner_filter.Apply(mask, local);
  if (out.first_replaced)
    Log("title mask: frame " + std::to_string(f) + ": the joiner's input (buttons " + Hex(local.buttons, 4) +
        ") replaced by nothing pressed, the first in the armed period that began at frame " +
        std::to_string(g_title_mask_armed_at));
  return out.sent;
}

void OnFrameOnline(PPCContext& ctx, uint8_t* base) {
  State& s = S();
  const double t0 = Now(s);
  const uint32_t f = s.frame++;
  if (s.quitting || s.ended) return;
  s.session_frame.store(int32_t(f));
  s.last_hook_ms.store(SteadyMs());
  // carry 2f: the game thread away from the frame hook for more than 50 ms
  if (s.last_hook_end_us && t0 - s.last_hook_end_us > 50000 && s.away_logged < 100) {
    ++s.away_logged;
    char line[112];
    std::snprintf(line, sizeof line, "frame %u: the game thread was %.1f ms away from the frame hook", f,
                  (t0 - s.last_hook_end_us) / 1000.0);
    Log(line);
  }
  if (f == 0) {
    s.mxcsr0 = _mm_getcsr() & 0xFFC0;
    s.unix_offset_ms = double(UnixMs()) - t0 / 1000.0;
    Event(s, UnixMs(), std::string("session start ") + (s.slot == 0 ? "host" : "joiner"));
    if (!CreateLive(s)) {
      live::FrameResult r;
      r.end = live::End::kInternal;
      r.end_frame = 0;
      r.why = "the session could not start (see the WARN line)";
      EndOnline(s, r, true);
      return;
    }
  }

  // P17 (design section 6): worker mode 4's end request and the frame hook's checks, before anything of frame f is hashed. The first
  // read ends on a request raised during the frame before, before PreFrame runs its checks or makes a section object (B2's fix check,
  // W2); PreFrame's checks may raise one; the second read ends on that.
  if (EndOnWorkerRequest(s, f)) return;
  det::PreFrame(f, base);
  if (EndOnWorkerRequest(s, f)) return;

  if (f == 0) ForceStash(ctx, base);
  TitleMaskFrame(f);

  // (1) the state entering f, and its checksum
  const double h0 = Now(s);
  HashRows(s, base, f);
  if (base[kFightState] == kFightRound) s.gate_open_frames.fetch_add(1);
  // P20: the decided worker mode is mixed in, so two PCs that decided differently disagree at the first compared frame (a desync)
  const uint32_t checksum = exec::WithWorkerMode(exec::FoldChecksum(int32_t(f), s.digest_row, s.sweep_row), s.workers_mode);
  const double h1 = Now(s);
  WriteFieldRow(s, base, f);

  // (2) dumps, requests, the forced desync (after hashing: the next frame's state differs)
  bool dump = false;
  while (!s.dump_frames.empty() && s.dump_frames.front() <= f) {
    dump = true;
    s.dump_frames.erase(s.dump_frames.begin());
  }
  if (dump) {
    Job job{Job::kDump, f, {}, {}};
    job.bytes.assign(base + kDataLo, base + kDataHi);
    Enqueue(std::move(job));
    if (s.heap_dump) EnqueueHeapDump(f);
  }
  if ((f % 15) == 0) PollRequests(s, f);
  static const std::string force = TestDirEnv("DOA4_NP_FORCE_DESYNC");
  if (!force.empty() && std::strtoul(force.c_str(), nullptr, 10) == f) {
    base[kMtState + 100] ^= 0x01;
    Log("forced desync: one byte of the MT state 0x833F7600 flipped at frame " + std::to_string(f));
  }
  // A mixed session: the scene generator made equal on both peers at this boundary, after the row and the field log, so the log shows what the
  // frame before it drew (np_digest.h says why, and what it leaves). The workers do not run beside this thread: in the serial order (mode 3)
  // only once main's 2 s wait in np_det_workers.cpp times out, and in the lanes order (mode 4) never, since a worker found inside a section
  // at the frame hook ends the session (det::PreFrame, before the hash); a frame that finds the generator's lock held is skipped and counted apart, and np_pair fails a pair
  // on any such frame and on a resync that did not cover every frame.
  static const bool no_resync = MixedOff("sync");
  if (ResyncsSceneGenerator(s.ho.suit_state) && !no_resync) {
    (ResyncSceneGenerator(base + kMainMt, f, base + kSceneMt) ? s.gen_sync_frames : s.gen_sync_locked).fetch_add(1);
  }
  PokeAt(base, f);
  SetCvarAt(f);

  // (3) the unlock
  UnlockStep(s, f);

  // (4) the determinism boundary (R1: before any wait for the other side)
  const double d0 = Now(s);
  det::OnFrame(f, ctx, base);
  const double det_us = Now(s) - d0;
  // The third read (a guard; design section 6): a request found after det::OnFrame ends the session before step 5 (so a script's
  // quit of this frame is not acted on) and before step 6 hands this frame's checksum and input to the other PC.
  if (EndOnWorkerRequest(s, f)) return;

  // (5) the local pad
  Pad local;
  std::vector<ScriptEvent::Kind> fired;
  if (s.local_script) {
    const FrameInput in = s.queue.Next(f, &fired);
    local = in.pad[s.slot];
  } else if (s.host.read_local_pad) {
    Pad p;
    if (s.host.read_local_pad(&p)) local = p;
  }
  local = TitleMaskLocalPad(s, f, local);  // before the pad enters the lockstep (np_title_mask.h)
  bool shot = false;
  for (ScriptEvent::Kind k : fired) {
    if (k == ScriptEvent::kShot) shot = true;
    if (k == ScriptEvent::kQuit) {
      s.live->Leave(int32_t(f));
      Log("script quit: leaving at frame " + std::to_string(f));
    }
  }

  // (6) lockstep. DOA4_NP_TEST_NO_CHECK (test dir only): both copies hand over a constant, so a session whose peers differ runs
  // on and the digest, sweep and field files record the whole fight (a measurement; a real session never has this).
  static const bool no_check = !TestDirEnv("DOA4_NP_TEST_NO_CHECK").empty();
  s.in_hold.store(true);
  const live::FrameResult r = s.live->Frame(int32_t(f), no_check ? 0u : checksum, local);
  s.in_hold.store(false);
  {
    std::lock_guard lk(s.result_mu);
    s.last_result = r;
  }
  if (!r.ok) {
    if (r.end == live::End::kDesync) {
      Job job{Job::kDump, f, {}, {}};
      job.bytes.assign(base + kDataLo, base + kDataHi);
      Enqueue(std::move(job));
    }
    EndOnline(s, r, true);
    return;
  }
  s.staged = r.input;
  WriteRows(s, f);  // the rows of the frames that advanced: a replay of rec.d4r hashes exactly these

  // (7) shots
  while (!s.shot_frames.empty() && s.shot_frames.front() <= f) {
    shot |= s.shot_frames.front() == f;
    s.shot_frames.erase(s.shot_frames.begin());
  }
  if (s.shot_every && f % s.shot_every == 0) shot = true;
  if (shot) Enqueue({Job::kShot, f, {}});

  // (8) timing: online hook = the frame hook's time minus det, wait and pacer (net included; ruling F19)
  const double t1 = Now(s);
  const double net = double(r.timing.net_us), wait = double(r.timing.wait_us), pacer = double(r.timing.pacer_us);
  const double hook = std::max(0.0, t1 - t0 - det_us - wait - pacer), hash = h1 - h0;
  s.sum_det_us += det_us;
  s.max_det_us = std::max(s.max_det_us, det_us);
  s.sum_hook_us += hook;
  s.max_hook_us = std::max(s.max_hook_us, hook);
  s.sum_hash_us += hash;
  s.max_hash_us = std::max(s.max_hash_us, hash);
  s.sum_net_us += net;
  s.max_net_us = std::max(s.max_net_us, net);
  s.sum_wait_us += wait;
  s.max_wait_us = std::max(s.max_wait_us, wait);
  s.sum_pacer_us += pacer;
  const float ahead = s.live->frames_ahead();
  s.sum_ahead += ahead;
  if (s.last_frame_qpc) {
    const double period = t0 - double(s.last_frame_qpc);
    s.sum_period_us += period;
    s.max_period_us = std::max(s.max_period_us, period);
  }
  // Audio diagnostics: a line for every frame slower than 30 ms or with an output dropout since the last hook.
  {
    uint64_t fills = 0;
    uint32_t depth = 0;
    rex_audio_out_stats(&fills, &depth);
    if (!s.adiag_init) {
      s.adiag_init = true;
      s.adiag_fills = fills;
    }
    const uint64_t new_fills = fills - s.adiag_fills;
    s.adiag_fills = fills;
    s.adiag_window_fills += new_fills;
    s.adiag_window_min_depth = std::min(s.adiag_window_min_depth, depth);
    const double period_ms = s.last_frame_qpc ? (t0 - double(s.last_frame_qpc)) / 1000 : 0;
    if ((period_ms > 30 || new_fills) && s.adiag_lines < 4000) {
      ++s.adiag_lines;
      const det::BoundaryTimes bt = det::LastBoundaryTimes();
      char line[440];
      std::snprintf(line, sizeof(line),
                    "adiag: frame %u period %.1f ms (game between hooks %.1f, previous hook %.1f) | this hook %.1f ms: "
                    "det %.1f (loader %.1f cri %.1f audio %.1f) wait %.1f net %.1f pacer %.1f | spin %u (%.1f ms, "
                    "lr %08X) | out silence +%llu depth %u | vblank counter %08X",
                    f, period_ms, std::max(0.0, period_ms - s.adiag_prev_hook_us / 1000), s.adiag_prev_hook_us / 1000,
                    (t1 - t0) / 1000, det_us / 1000, bt.loader_ms, bt.cri_ms, bt.audio_ms, wait / 1000, net / 1000,
                    pacer / 1000, bt.spin_steps, bt.spin_ms, bt.spin_lr, static_cast<unsigned long long>(new_fills),
                    depth, rex::memory::load_and_swap<uint32_t>(base + 0x831A7AC0));
      Log(line);
    }
    s.adiag_prev_hook_us = t1 - t0;
  }
  s.last_frame_qpc = int64_t(t0);
  {
    std::lock_guard lk(s.timing_mu);
    s.timing.frame = int32_t(f);
    s.timing.delay = s.ho.delay;
    s.timing.frames_ahead = ahead;
    s.timing.ping_ms = s.live->ping_ms();  // fix round I1: GekkoNet's round trip (np_live refreshes it every frame)
    s.timing.net_us = net;
    s.timing.wait_us = wait;
    s.timing.pacer_us = pacer;
    s.timing.hook_us = hook;
    s.timing.hash_us = hash;
    s.timing.holds = r.holds;  // ruling F8
  }
  if (++s.window == 600) {
    char line[512];
    std::snprintf(line, sizeof(line),
                  "frame %u: hook avg %.1f us max %.1f us, hash avg %.1f us max %.1f us, "
                  "det wait avg %.1f us max %.1f us, frame period avg %.3f ms (%.2f fps) max %.2f ms, "
                  "net avg %.1f us max %.1f us, wait avg %.1f us max %.1f us, pacer avg %.1f us, holds %u, ahead avg %.2f",
                  f, s.sum_hook_us / 600, s.max_hook_us, s.sum_hash_us / 600, s.max_hash_us, s.sum_det_us / 600,
                  s.max_det_us, s.sum_period_us / 600 / 1000, 600e6 / std::max(1.0, s.sum_period_us),
                  s.max_period_us / 1000, s.sum_net_us / 600, s.max_net_us, s.sum_wait_us / 600, s.max_wait_us,
                  s.sum_pacer_us / 600, unsigned(r.holds), s.sum_ahead / 600);
    Log(line);
    {
      char a[260];
      std::snprintf(a, sizeof a,
                    "adiag: frames %u-%u: %llu output silence chunks, min queue depth %u (%u lines so far); vblank counter "
                    "%08X",
                    f - 599, f, static_cast<unsigned long long>(s.adiag_window_fills),
                    s.adiag_window_min_depth == UINT32_MAX ? 0u : s.adiag_window_min_depth, s.adiag_lines,
                    rex::memory::load_and_swap<uint32_t>(base + 0x831A7AC0));
      Log(a);
      s.adiag_window_fills = 0;
      s.adiag_window_min_depth = UINT32_MAX;
    }
    LogNetStats(s, "at frame " + std::to_string(f));
    // R10: the MXCSR control bits against the value at the session's start, logged once per change
    const uint32_t now_csr = _mm_getcsr() & 0xFFC0;
    if (MxcsrControlDiffers(now_csr, s.mxcsr0) && s.mxcsr_logged != now_csr) {
      s.mxcsr_logged = now_csr;
      char m[112];
      std::snprintf(m, sizeof m, "MXCSR control bits %04X differ from the session start's %04X (frame %u)", now_csr,
                    s.mxcsr0, f);
      Log(m);
    }
    s.window = 0;
    s.sum_hook_us = s.max_hook_us = s.sum_hash_us = s.max_hash_us = 0;
    s.sum_det_us = s.max_det_us = 0;
    s.sum_period_us = s.max_period_us = 0;
    s.sum_net_us = s.max_net_us = s.sum_wait_us = s.max_wait_us = s.sum_pacer_us = s.sum_ahead = 0;
  }
  s.last_hook_end_us = Now(s);
}

// The frame hook: runs at the loop head before frame f. The state hashed here
// is the state entering frame f (everything frame f - 1 did).
void OnFrame(PPCContext& ctx, uint8_t* base) {
  State& s = S();
  if (s.mode == Mode::kOnline) {
    OnFrameOnline(ctx, base);
    return;
  }
  const double t0 = Now(s);
  uint32_t f = s.frame++;
  if (s.quitting) return;
  // A replay ends where its recording ends: it hashes exactly the frames the record run hashed.
  if (s.mode == Mode::kReplay && f >= s.replay.frames.size()) {
    Quit(s, "end of the recording");
    return;
  }
  // P17: the frame hook's checks of worker mode 4, then its end request, both before anything of frame f is hashed (design 6).
  det::PreFrame(f, base);
  if (std::string cause; det::EndRequested(&cause)) {
    Quit(s, "lanes end request: " + cause);
    return;
  }
  TitleMaskFrame(f);  // the title mask's edge lines (np_title_mask.h); a record or replay never masks
  // Rollback milestone 2 (rb_snap.h): the save / restore test of a record run. A restore puts the game back at an
  // earlier boundary, so the frame counter goes back with it and those frames run again with their recorded input.
  rb::SnapStep snap;
  if (s.mode == Mode::kRecord && rb::SnapActive()) {
    snap = rb::SnapBoundary(f, base, base[kFightState], &ctx);
    if (snap.rewind) {
      f = snap.frame;
      s.frame = f + 1;
    }
  }

  // 1. Hash the state entering frame f.
  const double h0 = Now(s);
  HashRows(s, base, f);
  WriteRows(s, f);
  const double h1 = Now(s);
  bool dump = false;
  while (!s.dump_frames.empty() && s.dump_frames.front() <= f) {  // (a request lands on f + 1)
    dump = true;
    s.dump_frames.erase(s.dump_frames.begin());
  }
  if (dump) {
    Job job{Job::kDump, f, {}, {}};
    job.bytes.assign(base + kDataLo, base + kDataHi);
    Enqueue(std::move(job));
    if (s.heap_dump) EnqueueHeapDump(f);
  }
  PokeAt(base, f);  // DOA4_NP_POKE: a scripted run sets up a state its input cannot reach

  // 2. Requests; the unlock of a replay of a session (R21: the frame hook's step 3, before det); the input of frame f.
  if ((f % 15) == 0) PollRequests(s, f);
  UnlockStep(s, f);
  std::vector<ScriptEvent::Kind> fired;
  if (s.mode == Mode::kReplay) {
    s.staged = s.replay.frames[f];
  } else if (snap.replay) {
    s.staged = *snap.input;  // (already in the recording: written by the first pass)
  } else {
    s.staged = s.queue.Next(f, &fired);
    if (s.rec) {
      const std::string bytes = EncodeRecFrame(s.staged);
      std::fwrite(bytes.data(), 1, bytes.size(), s.rec);
    }
    if (snap.record) rb::SnapRecordInput(s.staged);
  }
  const double d0 = Now(s);
  det::OnFrame(f, ctx, base);
  const double det_us = Now(s) - d0;
  if (std::string cause; det::EndRequested(&cause)) {  // the second read (design 6): a request raised since the first ends the run here
    Quit(s, "lanes end request: " + cause);
    return;
  }

  // 3. Screenshots and the end of the run.
  bool shot = false;
  for (ScriptEvent::Kind k : fired) {
    if (k == ScriptEvent::kShot) shot = true;
    if (k == ScriptEvent::kQuit) s.quit_frame = std::min(s.quit_frame, f);
  }
  while (!s.shot_frames.empty() && s.shot_frames.front() <= f) {
    shot |= s.shot_frames.front() == f;
    s.shot_frames.erase(s.shot_frames.begin());
  }
  if (s.shot_every && f % s.shot_every == 0) shot = true;
  if (shot) Enqueue({Job::kShot, f, {}});
  // DOA4_NP_GPUTRACE=f,f,... (a debug test switch, record and replay runs): the SDK writes one frame of the GPU command stream as
  // an .xtr file under --trace_gpu_prefix, from the next swap. Issue #10's verification raises the slit rate with it.
  while (!s.gpu_trace_frames.empty() && s.gpu_trace_frames.front() <= f) {
    if (s.gpu_trace_frames.front() == f) {
      auto* graphics = dynamic_cast<rex::graphics::GraphicsSystem*>(rex::Runtime::instance()->graphics_system());
      if (graphics) graphics->RequestFrameTrace();
      Log("gpu trace at frame " + std::to_string(f) + (graphics ? ": requested" : ": NOT requested, no graphics system"));
    }
    s.gpu_trace_frames.erase(s.gpu_trace_frames.begin());
  }
  if (f >= s.quit_frame) {
    Quit(s, "quit frame");
    return;
  }

  // 4. Timing: hook cost (without the determinism layer's waits), hash cost,
  // the determinism layer (audio wait), frame period; 600-frame averages.
  const double t1 = Now(s);
  const double hook = t1 - t0 - det_us, hash = h1 - h0;
  s.sum_det_us += det_us;
  s.max_det_us = std::max(s.max_det_us, det_us);
  s.sum_hook_us += hook;
  s.max_hook_us = std::max(s.max_hook_us, hook);
  s.sum_hash_us += hash;
  s.max_hash_us = std::max(s.max_hash_us, hash);
  if (s.last_frame_qpc) {
    const double period = t0 - double(s.last_frame_qpc);
    s.sum_period_us += period;
    s.max_period_us = std::max(s.max_period_us, period);
  }
  s.last_frame_qpc = int64_t(t0);
  if (++s.window == 600) {
    char line[320];
    std::snprintf(line, sizeof(line),
                  "frame %u: hook avg %.1f us max %.1f us, hash avg %.1f us max %.1f us, "
                  "det wait avg %.1f us max %.1f us, frame period avg %.3f ms (%.2f fps) max %.2f ms",
                  f, s.sum_hook_us / 600, s.max_hook_us, s.sum_hash_us / 600, s.max_hash_us,
                  s.sum_det_us / 600, s.max_det_us, s.sum_period_us / 600 / 1000,
                  600e6 / std::max(1.0, s.sum_period_us), s.max_period_us / 1000);
    Log(line);
    s.window = 0;
    s.sum_hook_us = s.max_hook_us = s.sum_hash_us = s.max_hash_us = 0;
    s.sum_det_us = s.max_det_us = 0;
    s.sum_period_us = s.max_period_us = 0;
  }
}

// Opens the hash files, builds the sweep masks and starts the writer (every mode).
void OpenHashFiles(State& s) {
  const uint32_t nblocks = (kDataHi - kDataLo) / kBlock;
  // A session's hand-off decides; a record or replay process has none (kNone), and a replay of a suits session is refused (MetaMismatch).
  const rules::SuitSession suits = s.mode == Mode::kOnline ? s.ho.suit_state : rules::SuitSession::kNone;
  s.regions = DigestRegions(suits);
  if (TestSwitch("DOA4_NP_EXTRA_REGIONS")) {  // hunt: the stage-effect timers and a vblank-like counter
    s.regions.push_back({"stage_fx", 0x82EDA260, 0x4A0, {}});
    s.regions.push_back({"ctr_831A7AC0", 0x831A7AC0, 0x20, {}});
  }
  s.digest = _wfopen((s.dir / "digest.d4d").wstring().c_str(), L"wb");
  if (s.digest) {
    const std::string head = EncodeDigestHeader(s.regions);
    std::fwrite(head.data(), 1, head.size(), s.digest);
  }
  s.sweep = _wfopen((s.dir / "sweep.d4s").wstring().c_str(), L"wb");
  if (s.sweep) {
    const std::string head = EncodeSweepHeader(kDataLo, kDataHi, kBlock, s.sweep_per_frame);
    std::fwrite(head.data(), 1, head.size(), s.sweep);
  }
  {
    const std::vector<std::pair<uint32_t, uint32_t>> ranges = SweepRanges(suits);
    s.block_regions = BlockRegions(kDataLo, kBlock, nblocks, ranges);
    uint32_t masked = 0, blocks = 0;
    for (const Region& b : s.block_regions) {
      blocks += b.masks.empty() ? 0 : 1;
      for (const Mask& m : b.masks) masked += m.length;
    }
    if (!SweepOn(suits)) Log("sweep off: a mixed session checks " + std::to_string(s.regions.size()) + " listed regions each frame");
    Log("sweep masks: " + std::to_string(ranges.size()) + " ranges, " + std::to_string(masked) +
        " bytes in " + std::to_string(blocks) + " blocks hashed as zero; and every SDK handle stash word (the word "
        "after a \"REX\\0\" header signature) hashed as zero");
    s.stash_logged.assign(nblocks, 0);
  }
  s.counters = _wfopen((s.dir / "counters.d4k").wstring().c_str(), L"wb");
  if (s.counters) {
    const std::string head = EncodeCountersHeader(det::CounterNames());
    std::fwrite(head.data(), 1, head.size(), s.counters);
  }
  s.writer = std::thread(WriterLoop);
}

// Opens np_log.txt (with the lines EarlyLog kept) and the QPC scale.
void OpenLog(State& s) {
  s.log = _wfopen((s.dir / "np_log.txt").wstring().c_str(), L"w");
  LARGE_INTEGER freq;
  QueryPerformanceFrequency(&freq);
  s.qpc_us = 1e6 / double(freq.QuadPart);
  std::vector<std::string> early;
  {
    std::lock_guard lk(g_early_mu);
    early.swap(g_early);
  }
  std::lock_guard lk(s.log_mu);
  if (s.log) {
    for (const std::string& l : early) std::fprintf(s.log, "%s\n", l.c_str());
    std::fflush(s.log);
  }
}

void ReadSweepSetting(State& s, const std::string& sweep) {
  const uint32_t nblocks = (kDataHi - kDataLo) / kBlock;
  if (sweep == "all") {
    s.sweep_per_frame = nblocks;
  } else if (!sweep.empty()) {
    s.sweep_per_frame = std::clamp<uint32_t>(std::strtoul(sweep.c_str(), nullptr, 10), 1, nblocks);
  }
}

void StartOnline(Host host) {
  State& s = S();
  s.mode = Mode::kOnline;
  s.host = std::move(host);
  s.ho = *s.host.online;
  s.slot = s.ho.role == handoff::Role::kHost ? 0 : 1;
  s.seed = s.ho.seed;
  s.dir = s.host.session_dir;
  det::AllowFileTimes(true);  // two installs: the fixed file times (np_det.cpp filetimes), unless DOA4_NP_FIX clears it
  std::error_code ec;
  std::filesystem::create_directories(s.dir / "shots", ec);
  OpenLog(s);
  Log("build " + BuildId() + " release " + s.host.release + " data " + DataId(s.host.game_data_root) + " fixes " +
      det::FixSetName());
  char tok[16];
  std::snprintf(tok, sizeof tok, "%08X", unsigned(s.ho.session_token));
  Log(std::string("session: ") + (s.slot == 0 ? "host" : "joiner") + ", delay " + std::to_string(s.ho.delay) +
      ", token " + tok + ", peer " + rules::EndpointText(s.ho.peer) + ", seed " + std::to_string(s.seed) + ", swimsuits " +
      rules::SuitSessionName(s.ho.suit_state) + ", holders " + std::to_string(unsigned(s.ho.suit_holders)));
  s.events = _wfopen((s.dir / "events.txt").wstring().c_str(), L"a");
  ReadSweepSetting(s, TestDirEnv("DOA4_NP_SWEEP"));
  if (!SweepOn(s.ho.suit_state)) s.sweep_per_frame = 0;  // whatever a test switch asked: both peers fold the same empty row
  s.unlock = true;
  s.guest_meta = GuestMeta(s.ho.guest_settings);
  s.unlock_meta = "1";
  // Task 5: a session with suit tables says so; a replay builds no such tables, so it refuses that recording with the reason.
  // A session without suits writes no key: its recording stays what it was.
  const std::string suits_meta =
      s.ho.suit_state == rules::SuitSession::kNone ? "" : "suits=" + std::string(rules::SuitSessionName(s.ho.suit_state)) + "\n";
  const std::string extra = "guest=" + s.guest_meta + "\nunlock=1\nguest_skipped=" +
                            (g_skipped.empty() ? std::string("none") : g_skipped) + "\nsession=online role=" +
                            std::string(s.slot == 0 ? "host" : "joiner") + " delay=" + std::to_string(s.ho.delay) + "\n" + suits_meta +
                            start_rules::MetaLine(start_rules::MemoryWriteArmed());  // fix round 1: a replay arms from it
  // The worker order's inputs, before CurrentMeta (its workers= line is the decision). Lockstep port B3: the order is the host's, from
  // the hand-off's worker_order byte (0 lanes, 1 serial; range-checked by handoff::Unpack), the same byte in both session processes;
  // this process never reads the netplay_worker_order key. A session runs lanes (mode 4) unless the host's key says serial.
  det::SetWorkerInputs(true, s.ho.worker_order == 1, false, std::string());
  const std::string meta = CurrentMeta(s.host.game_data_root, s.sweep_per_frame, extra);
  s.workers_mode = det::WorkersMode();  // decided by CurrentMeta's workers= line: latched once, mixed into every checksum (P20)
  s.rec = _wfopen((s.dir / "rec.d4r").wstring().c_str(), L"wb");
  const std::string head = EncodeRecHeader(s.seed, 0, meta);
  if (s.rec) std::fwrite(head.data(), 1, head.size(), s.rec);
  if (const std::string path = TestDirEnv("DOA4_NP_LOCAL_SCRIPT"); !path.empty()) {
    std::string text, error;
    Script script;
    if (!ReadShared(path, &text) || !ParseScript(text, &script, &error)) {
      Log("local script " + path + ": " + (error.empty() ? "unreadable" : error));
    } else {
      s.queue.Append(script, 0);
      s.local_script = true;
      Log("local script " + path + ": " + std::to_string(script.frames.size()) + " frames, column " +
          std::to_string(s.slot));
    }
  }
  s.shot_frames = FrameList(TestDirEnv("DOA4_NP_SHOTS"));
  s.shot_every = std::strtoul(TestDirEnv("DOA4_NP_SHOT_EVERY").c_str(), nullptr, 10);
  s.dump_frames = FrameList(TestDirEnv("DOA4_NP_DUMP"));
  s.heap_dump = TestDirEnv("DOA4_NP_HEAPDUMP") == "1";
  OpenHashFiles(s);
  OpenFieldLog(s, TestDirEnv("DOA4_NP_TEST_FIELDS"));
  det::Start(s.seed, s.dir);
  s.running.store(true);
  s.watch = std::thread(WatchLoop);
  g_active.store(true, std::memory_order_release);
  Log("session on: online, " + std::string(s.slot == 0 ? "host" : "joiner") + ", sweep " +
      std::to_string(s.sweep_per_frame) + " blocks/frame");
}

}  // namespace

bool Active() { return g_active.load(std::memory_order_relaxed); }

const FrameInput* StagedInput() { return Active() ? &S().staged : nullptr; }

uint32_t CurrentFrame() { return S().frame ? S().frame - 1 : 0; }

uint64_t SessionSeed() { return S().seed; }

uint64_t BuildIdValue() {
  BuildIdCache& c = Bid();
  std::call_once(c.once, [&] { c.value = ComputeBuildId(&c.unreadable); });
  return c.value;
}

const char* TestSwitch(const char* name) {
  if (!SwitchesAllowed(g_switch_online.load(), g_switch_test_dir.load())) return nullptr;
  return std::getenv(name);
}

void SetSwitchContext(bool online, bool test_dir) {
  g_switch_online.store(online);
  g_switch_test_dir.store(test_dir);
}

void EarlyLog(const std::string& line) {
  REXLOG_INFO("{}", line);
  std::lock_guard lk(g_early_mu);
  g_early.push_back(line);
}

bool ApplyGuestText(const std::string& text, std::string* why, bool* touched) {
  why->clear();
  bool any_set = false;
  std::string skipped;
  const std::string err = handoff::ApplyGuestSettings(
      text, [&](const std::string& name, const std::string& value) {
        // Fix round M1: only the three names this build is known not to register (np_restart.h
        // KnownUnregisteredSetting: nothing in this exe reads them, and both sides run the same build - the hand-off's
        // build id is checked first) are skipped; any other unknown name is refused like a refused value.
        if (!rex::cvar::GetFlagInfo(name)) {
          if (!restart::KnownUnregisteredSetting(name)) return false;
          skipped += (skipped.empty() ? "" : ",") + name;
          return true;
        }
        any_set = true;  // fix round I1: from here on this process holds host-imposed values
        return rex::cvar::SetFlagByName(name, value);
      });
  if (touched) *touched = any_set;
  g_skipped = skipped;
  if (!err.empty()) {
    *why = err;
    EarlyLog("WARN session: guest settings refused: " + err);
    return false;
  }
  bool same = true;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string::npos) end = text.size();
    const std::string line = text.substr(pos, end - pos);
    pos = end + 1;
    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string name = line.substr(0, eq), value = line.substr(eq + 1);
    if (!rex::cvar::GetFlagInfo(name) && restart::KnownUnregisteredSetting(name)) {
      EarlyLog("[doa4][NET] guest setting " + name + "=" + value + " (not registered in this build: skipped)");
      continue;
    }
    const std::string back = rex::cvar::Query<std::string>(name);
    EarlyLog("[doa4][NET] guest setting " + name + "=" + value + " (read back " + back + ")");
    if (back != value) {
      same = false;
      EarlyLog("WARN session: guest setting " + name + " reads back " + back + ", not " + value);
      if (why->empty()) *why = "guest setting " + name + " reads back " + back + ", not " + value;
    }
  }
  return same;
}

void PrepareReplayRules() {
  State& s = S();
  if (Env("DOA4_NP") != "replay") return;
  std::string bytes, error, note;
  Recording rec;
  if (!ReadFile(Env("DOA4_NP_REC"), &bytes) || !DecodeRecording(bytes, &rec, &error, &note)) return;  // Start says why
  const std::string guest = MetaValue(rec.meta, "guest");
  const std::string unlock = MetaValue(rec.meta, "unlock");
  if (guest != "(none)") {
    std::string text = guest;
    std::replace(text.begin(), text.end(), ';', '\n');
    // R13: a recording made before one of the port's own carried settings existed applies it at its cvar default (a
    // hand-off is never completed this way). The meta compared below stays the recording's own text.
    std::vector<std::pair<std::string, std::string>> filled;
    text = handoff::CompleteGuestText(
        text, handoff::TextSource::kReplay,
        [](const std::string& name) {
          const rex::cvar::FlagEntry* flag = rex::cvar::GetFlagInfo(name);
          return flag ? flag->default_value : std::string();
        },
        &filled);
    for (const auto& [name, value] : filled) {
      EarlyLog("replay: the recording has no " + name + "; using its default " + value +
               " (recorded before this setting existed)");
    }
    std::string why;
    if (ApplyGuestText(text, &why, nullptr)) {
      EarlyLog("replay: the recording's guest settings applied (R21)");
    } else {
      EarlyLog("replay: the recording's guest settings could not be applied: " + why);
    }
    s.guest_meta = guest;
  }
  if (unlock != "(none)") {
    s.unlock_meta = unlock;
    s.unlock = unlock == "1";
    EarlyLog("replay: the recording's unlock=" + unlock + (s.unlock ? " (the frame hook unlocks everything)" : ""));
  }
  // Starting rules (fix round 1): a live armed session wrote the rules in memory; its replay starts from ud_start, the
  // unedited save, so it arms from the recording's key and makes the same write. No key: not armed (a recording made
  // before the key existed; only the unreleased sf2-5a made armed recordings without it).
  const std::string rules = MetaValue(rec.meta, start_rules::kMetaKey);
  const bool armed = start_rules::ArmedFromMeta(rules);
  start_rules::ArmMemoryWrite(armed);
  EarlyLog(rules == "(none)"
               ? std::string("replay: start rules: the recording has no start_rules key: no in-memory write")
               : "replay: start rules: the recording's start_rules=" + rules +
                     (armed ? ": written in memory at the first match-rule load" : ": no in-memory write"));
}

bool Online() { return S().mode == Mode::kOnline; }

bool Replaying() { return S().mode == Mode::kReplay; }

std::optional<std::string> SessionGuestValue(std::string_view name) {
  const State& s = S();
  if (s.mode == Mode::kOnline) return handoff::GuestSettingValue(s.ho.guest_settings, name);
  if (s.mode == Mode::kReplay) return handoff::GuestMetaValue(s.guest_meta, name);
  return std::nullopt;
}

bool SessionSuitsMixed() {
  static const bool off = MixedOff("slot");
  return Online() && S().ho.suit_state == rules::SuitSession::kMixed && !off;
}

std::optional<uint8_t> SessionMixedSuitHolders() {
  if (!Online() || S().ho.suit_state != rules::SuitSession::kMixed) return std::nullopt;
  return S().ho.suit_holders;
}

std::optional<bool> SessionFullBust() {
  if (!Online()) return std::nullopt;
  const std::optional<std::string> value = SessionGuestValue("doa4_suits_full_bust");
  return value ? std::optional<bool>(*value == "true") : std::nullopt;
}

// The hold banner is up (a hold has lasted >= 1 s and not ended yet); UI thread.
bool BannerWaiting() { return S().banner_shown.load(); }

int32_t SessionFrame() { return S().session_frame.load(); }

bool SessionRefused() { return S().refused.load(); }

live::FrameResult LastResult() {
  State& s = S();
  std::lock_guard lk(s.result_mu);
  return s.last_result;
}

void RequestLeave() {
  State& s = S();
  const int32_t at = s.session_frame.load() + 1;
  int32_t cur = s.pending_leave.load();
  while (at < cur && !s.pending_leave.compare_exchange_weak(cur, at)) {
  }
  if (live::Session* l = s.live_ptr.load()) l->Leave(at);
}

void PeerLeft(int32_t frame, wire::LeaveReason reason) {
  State& s = S();
  s.pending_peer_left.store(uint64_t(uint8_t(reason)) << 32 | uint32_t(frame));
  if (live::Session* l = s.live_ptr.load()) l->PeerLeft(frame, reason);
}

NetTiming LastTiming() {
  State& s = S();
  std::lock_guard lk(s.timing_mu);
  return s.timing;
}

void Abort(const std::string& reason) {
  State& s = S();
  if (s.mode != Mode::kOnline || s.ended) return;
  live::FrameResult r;
  r.end = live::End::kInternal;
  r.end_frame = 0;
  r.why = reason;
  EndOnline(s, r, false);
}

// This file reaches the SDK's simde_mm_dp_ps redirect the way every generated file does
// (generated/default/dead_or_alive_4_init.h -> <rex/ppc.h> -> intrinsics.h -> dot_product.h), so the lambda below
// meets the same macro the recompiled code does.
std::string DotProductSelfTest() {
  return selftest::CanonicalNaN([](__m128 a, __m128 b) { return simde_mm_dp_ps(a, b, 0xFF); });
}

void Start(Host host) {
  State& s = S();
  if (host.online) {
    StartOnline(std::move(host));
    return;
  }
  const std::string mode = Env("DOA4_NP");
  if (mode != "record" && mode != "replay") return;
  s.mode = mode == "record" ? Mode::kRecord : Mode::kReplay;
  s.host = std::move(host);
  s.dir = std::filesystem::path(Env("DOA4_NP_DIR"));
  if (s.dir.empty()) {
    REXLOG_ERROR("[doa4][NP] DOA4_NP={} needs DOA4_NP_DIR; session off", mode);
    s.mode = Mode::kOff;
    return;
  }
  std::error_code ec;
  std::filesystem::create_directories(s.dir / "shots", ec);
  OpenLog(s);
  // The sweep setting is part of the recording's meta, so it is read before the recording is opened.
  ReadSweepSetting(s, Env("DOA4_NP_SWEEP"));
  // R21: a record run writes its own guest text and unlock=0; a replay writes the keys it applied
  // (PrepareReplayRules), and neither key when the recording has none (a phase-0 recording stays replayable:
  // "(none)" vs "(none)").
  std::string extra;
  if (s.mode == Mode::kRecord) {
    const std::string guest = handoff::CaptureGuestSettings(
        [](const std::string& name) { return rex::cvar::Query<std::string>(name); });
    s.guest_meta = GuestMeta(guest);
    s.unlock_meta = "0";
    extra = "guest=" + s.guest_meta + "\nunlock=0\n";
  } else {
    if (s.guest_meta != "(none)") extra += "guest=" + s.guest_meta + "\n";
    if (s.unlock_meta != "(none)") extra += "unlock=" + s.unlock_meta + "\n";
  }

  std::string error;
  std::string note;                                      // a replay's decode note
  const std::filesystem::path rec = Env("DOA4_NP_REC");  // a replay's recording
  if (s.mode == Mode::kReplay) {
    std::string bytes;
    if (!ReadFile(rec, &bytes) || !DecodeRecording(bytes, &s.replay, &error, &note)) {
      // A replay that cannot start ends the run like a refusal does: left running it would boot a normal
      // game and wait at the title for a test tool's timeout (or for a person).
      Log("cannot replay " + rec.string() + ": " + (error.empty() ? "unreadable" : error));
      s.mode = Mode::kOff;
      if (s.host.quit) s.host.quit();
      return;
    }
    // fix-filetimes: a replay of an online session's recording (its fixes list filetimes) runs with the fixed file
    // times that session had; a record run's recording keeps the real ones (np_core.h SessionFixes)
    det::AllowFileTimes(MetaFileTimes(s.replay.meta));
  } else {
    det::AllowFileTimes(false);
  }
  // The worker order's inputs, before CurrentMeta (its workers= line is the decision): a replay runs the order its recording names
  // (MetaValue answers "(none)" for a recording without the line, which the decision refuses: mode 3 and a WARN line).
  det::SetWorkerInputs(false, false, s.mode == Mode::kReplay,
                       s.mode == Mode::kReplay ? MetaValue(s.replay.meta, "workers") : std::string());
  const std::string meta = CurrentMeta(s.host.game_data_root, s.sweep_per_frame, extra);

  if (s.mode == Mode::kReplay) {
    s.seed = s.replay.seed;
    Log("replay " + rec.string() + ": " + std::to_string(s.replay.frames.size()) + " frames, seed " +
        std::to_string(s.seed) + (note.empty() ? "" : " (" + note + ")"));
    // A recording made by another build, game data, fix set, worker mode, sweep setting or tweak state would end in
    // a desync nobody can read: refuse it, with the reason (DOA4_NP_ALLOW_MISMATCH=1 is for hunting).
    if (const std::string why = MetaMismatch(s.replay.meta, meta); !why.empty()) {
      if (Env("DOA4_NP_ALLOW_MISMATCH") != "1") {
        Log("refused: the recording was made with a different " + why);
        s.mode = Mode::kOff;
        if (s.host.quit) s.host.quit();
        return;
      }
      Log("replaying anyway (DOA4_NP_ALLOW_MISMATCH=1): " + why);
    }
  } else {
    if (const std::string seed = Env("DOA4_NP_SEED"); !seed.empty()) {
      s.seed = std::strtoull(seed.c_str(), nullptr, 0);
    }
    s.rec = _wfopen((s.dir / "rec.d4r").wstring().c_str(), L"wb");
    const std::string head = EncodeRecHeader(s.seed, 0, meta);
    if (s.rec) std::fwrite(head.data(), 1, head.size(), s.rec);
    if (const std::string path = Env("DOA4_NP_SCRIPT"); !path.empty()) {
      std::string text;
      Script script;
      if (!ReadFile(path, &text) || !ParseScript(text, &script, &error)) {
        Log("script " + path + ": " + (error.empty() ? "unreadable" : error));
      } else {
        s.queue.Append(script, 0);
        Log("script " + path + ": " + std::to_string(script.frames.size()) + " frames");
      }
    }
    // (the meta bytes of the header just written, not the meta string's size: a header written without
    // the meta must show 0 here)
    Log("record: seed " + std::to_string(s.seed) + ", " + std::to_string(head.size() - kRecHeaderBytes) +
        " bytes of meta");
  }
  if (const std::string q = Env("DOA4_NP_QUIT"); !q.empty()) s.quit_frame = std::strtoul(q.c_str(), nullptr, 10);
  s.shot_frames = FrameList(Env("DOA4_NP_SHOTS"));
  s.shot_every = std::strtoul(Env("DOA4_NP_SHOT_EVERY").c_str(), nullptr, 10);
  s.dump_frames = FrameList(Env("DOA4_NP_DUMP"));
  s.heap_dump = Env("DOA4_NP_HEAPDUMP") == "1";
  s.gpu_trace_frames = FrameList(Env("DOA4_NP_GPUTRACE"));

  OpenHashFiles(s);
  det::Start(s.seed, s.dir);
  g_active.store(true, std::memory_order_release);
  Log(std::string("session on: ") + mode + ", sweep " + std::to_string(s.sweep_per_frame) +
      " blocks/frame, quit frame " +
      (s.quit_frame == UINT32_MAX ? std::string("none") : std::to_string(s.quit_frame)));
}

void LogLine(const std::string& line) { Log(line); }

void NoteTitleMaskSprite(uint32_t sprite, bool visible) {
  if (!Active()) return;
  if (sprite != title_mask::kTitleLogoSprite && !title_mask::IsMenuSignal(sprite, visible)) return;
  std::lock_guard lk(g_title_mask_mu);
  g_title_mask.OnDraw(sprite, visible);  // applied at the frame's end (TitleMaskFrame)
}

// The writer captures through the presenter, so it must be done before the presenter goes. The race this
// closes (a queued shot captured while the presenter is torn down) cannot be forced by a test: the check
// is a GUARD, not a proof. A record run that quits on a shot frame must log that shot line before the
// "session writer joined" line, and the join line must be the last line. Probe, 3 runs each, writer slowed
// by 3 s: joined 0/3 leaked, detached 3/3 leaked (the capture ran after Shutdown had returned).
// The host's shutdown watchdog (5 s, armed in OnShutdown just before this) ends the process if the drain
// is slower: 36 queued shots took 1.9 s.
// Online: the session's transport stops first (bounded by 200 ms, Task 7), after the quit Leave when the session still
// runs (Task 15 G2); a session still running (the game was closed) ends as a leave without the offline relaunch; the
// watch and restart threads stop.
void Shutdown() {
  State& s = S();
  if (s.mode == Mode::kOff) return;
  if (s.mode == Mode::kOnline) {
    // Task 15 G2: a session still running when the game is closed is a quit: the Leave goes to the other player BEFORE
    // the transport stops (Lobby::QuitSession: 3 sends, at most 150 ms), so the other side ends at once with `peer left`
    // instead of waiting for its 10 s limit. An ended session (or none) only stops the transport.
    if (!s.ended.load() && s.host.quit_session) {
      const int32_t qf = s.session_frame.load() < 0 ? 0 : s.session_frame.load();
      const int sent = s.host.quit_session(qf);
      Log("quit: Leave to the other player at frame " + std::to_string(qf) + ": " + std::to_string(sent) +
          " of 3 sends handed to the socket within 150 ms");
    } else if (s.host.stop_transport) {
      s.host.stop_transport();
    }
    {
      std::lock_guard lk(s.watch_mu);
      s.watch_stop = true;
    }
    s.watch_cv.notify_all();
    if (s.watch.joinable()) s.watch.join();
    if (s.restarter.joinable()) s.restarter.join();
    if (!s.ended.exchange(true)) {  // no offline relaunch: the player closed the game
      const int32_t f = s.session_frame.load() < 0 ? 0 : s.session_frame.load();
      s.running.store(false);
      Log("session end: the game was closed");
      Log("session ended at frame " + std::to_string(f) + ": left");
      Log("checksums handed to GekkoNet: " + std::to_string(s.ex ? s.ex->saves_filled() : 0));
      Log("fight gate open on " + std::to_string(s.gate_open_frames.load()) + " frames");
      LogGeneratorSync(s);
      Event(s, UnixMs(), "session ended at frame " + std::to_string(f) + ": left");
      if (s.live) s.live->Close();
      CloseFiles(s);
      det::Stop();
      g_active.store(false, std::memory_order_release);
    }
    std::lock_guard lk(s.events_mu);
    if (s.events) std::fclose(s.events), s.events = nullptr;
  } else {
    Quit(s, "shutdown", /*ask_host=*/false);  // nothing if the session already quit
  }
  size_t left = 0;
  {
    std::lock_guard lk(s.job_mu);
    s.stop = true;
    left = s.jobs.size();
  }
  s.job_cv.notify_all();
  if (s.writer.joinable()) s.writer.join();  // writes what is queued, then returns
  Log("session writer joined (" + std::to_string(left) + " jobs were queued at shutdown)");
  std::lock_guard lk(s.log_mu);
  if (s.log) std::fclose(s.log), s.log = nullptr;
}

}  // namespace doa4::np

// ---- Hooks ----

extern "C" void doa4_fiber_prof_frame(uint8_t* base, uint32_t np_frame, uint32_t fight_state, void* ctx);

// 0.3.149 (rollback milestone 3): the time of each main-loop step in a SnapTest run (rb_snap.h SnapStepTime)
namespace {
struct LoopStepTimer {
  int step;
  bool on;
  std::chrono::steady_clock::time_point t0;
  explicit LoopStepTimer(int st)
      : step(st), on(doa4::np::Active() && doa4::rb::SnapActive()), t0(on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}) {}
  ~LoopStepTimer() {
    if (on) doa4::rb::SnapStepTime(step, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
  }
};
}  // namespace

REX_HOOK_RAW(sub_824F0F78) {
  LoopStepTimer t(1);
  __imp__sub_824F0F78(ctx, base);
}
REX_HOOK_RAW(sub_824F0B20) {
  LoopStepTimer t(2);
  __imp__sub_824F0B20(ctx, base);
}
REX_HOOK_RAW(sub_824F34D8) {
  LoopStepTimer t(3);
  __imp__sub_824F34D8(ctx, base);
}
REX_HOOK_RAW(sub_824F4878) {
  LoopStepTimer t(4);
  __imp__sub_824F4878(ctx, base);
}
REX_HOOK_RAW(sub_824F4398) {
  LoopStepTimer t(5);
  __imp__sub_824F4398(ctx, base);
}

REX_HOOK_RAW(sub_824F4498) {
  LoopStepTimer step_timer(0);
  if (doa4::lagtrace::On()) {  // the latency trace (doa4_lagtrace.h): the frame's start
    doa4::lagtrace::OnFrameStart(base[doa4::np::kFightState], doa4::np::Active(),
                                 doa4::np::det::On(doa4::np::det::kAudio));
  }
  doa4::intro_skip::CountFrame();  // the movie log's frame clock (doa4_intro_skip.h), host-only
  doa4_fiber_prof_frame(base, doa4::np::Active() ? uint32_t(doa4::np::CurrentFrame()) : 0,
                        base[doa4::np::kFightState], &ctx);  // DOA4_FIBER_PROF=1 (doa4_app_hooks.cpp)
  // The language code's frame step (doa4_language_hooks.h): every frame, in a session or not, before the frame's hash.
  doa4::language::OnFrame(base);
  if (doa4::np::Active()) doa4::np::OnFrame(ctx, base);
  if (doa4::lagtrace::On()) {
    doa4::lagtrace::OnFrameNpDone(doa4::np::Active() ? int64_t(doa4::np::CurrentFrame()) : -1);
  }
  if (!doa4::np::Active() && doa4::rb::WmapOn()) doa4::rb::WmapFrame(base);  // rollback milestone 1: offline write measurement
  __imp__sub_824F4498(ctx, base);
  if (doa4::lagtrace::On()) doa4::lagtrace::OnFrameFnDone();
  // The frame function stores the host-timed GPU frame time into 0x831008E8 / 0x831008E4, which the
  // game reads (HoldFrameTiming): in a session they hold a 60 fps frame's values.
  if (doa4::np::Active() && doa4::np::det::On(doa4::np::det::kClock)) doa4::np::HoldFrameTiming(base);
}

// MODE SELECT's DOA ONLINE item (the game's Xbox Live mode, which soft-locks on PC): while its caption is on screen the
// read loses A and START (doa4_online_item_block.h). Every process, sessions included: the rule's clock is the game's frame
// count, so both players of a session decide alike.
static void BlockOnlineItem(uint32_t user, uint32_t state, uint8_t* base) {
  if (!state) return;
  const uint16_t buttons = rex::memory::load_and_swap<uint16_t>(base + state + 4);  // XINPUT_GAMEPAD.wButtons
  const uint32_t frame = doa4::intro_skip::Frames();
  const uint16_t kept = doa4::online_item_block::Get().Filter(buttons, frame);
  if (kept == buttons) return;
  rex::memory::store_and_swap<uint16_t>(base + state + 4, kept);
  static std::atomic<int> s_logged{0};
  if (s_logged.fetch_add(1) < 8)
    REXLOG_INFO("[doa4][MENU] DOA ONLINE item: A/START dropped for user {} at frame {} (the game's online mode is blocked)",
                user, frame);
}

// START pressed together with BACK (doa4_pause_reset.h, issue #4's pause streaks): on the frame both go down the read
// hands the game BACK only, and START on the pad's next frame. Every process, sessions included: the clock is the game's
// frame count and the memory is what the game was given, so both players of a session decide alike. Before the DOA ONLINE
// block, which may still drop the delayed START. DOA4_PAUSE_RESET=off (a test switch) leaves the pads as they are, so one
// build shows the streaks beside the fix.
static void DelayStartWithBack(uint32_t user, uint32_t state, uint8_t* base) {
  if (!state) return;
  static const bool on = [] {
    const char* v = doa4::np::TestSwitch("DOA4_PAUSE_RESET");
    const bool off = v && std::string_view(v) == "off";
    if (off) REXLOG_WARN("[doa4][PAD] DOA4_PAUSE_RESET=off: START with BACK is not delayed (test switch)");
    return !off;
  }();
  if (!on) return;
  static std::mutex mu;
  static doa4::pause_reset::Pads pads;
  const uint16_t buttons = rex::memory::load_and_swap<uint16_t>(base + state + 4);  // XINPUT_GAMEPAD.wButtons
  uint16_t kept = 0;
  uint32_t delayed = 0, frame = 0;
  {
    std::lock_guard lk(mu);
    frame = doa4::intro_skip::Frames();  // read under the lock: the rule gets its frames in order
    kept = pads.Filter(user, buttons, frame);
    delayed = pads.Delayed();
  }
  if (kept == buttons) return;
  rex::memory::store_and_swap<uint16_t>(base + state + 4, kept);
  static std::atomic<int> s_logged{0};
  if (s_logged.fetch_add(1) < 16) {
    REXLOG_INFO("[doa4][PAD] START with BACK on one frame: user {} at frame {} gets {:#06x} for {:#06x} ({} so far; the pause opens "
                "one frame after the reset)",
                user, frame, kept, buttons, delayed);
  }
}

// r3 = user (0-3), r4 = X_INPUT_STATE* (be32 packet number, then the 12-byte
// XINPUT_GAMEPAD). Returns r3 = 0 (connected) or ERROR_DEVICE_NOT_CONNECTED.
// The start-up update notice (Task 15, R103; doa4_update_notice.h): the buttons this read hands the game, for the
// title's Start press. A read that failed hands nothing.
static void NoteTitlePad(uint32_t user, uint32_t state, uint8_t* base) {
  if (!state) return;
  const uint16_t buttons = rex::memory::load_and_swap<uint16_t>(base + state + 4);  // XINPUT_GAMEPAD.wButtons
  const uint32_t swap = doa4::intro_skip::Swaps();
  if (doa4::update_notice::Title().NotePad(user, buttons, swap)) {
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1) < 16)
      REXLOG_INFO("[doa4][UPDATE] title: START/A read by the game for user {} at swap {} while PRESS START is drawn",
                  user, swap);
  }
}

REX_HOOK_RAW(sub_82792040) {
  if (doa4::lagtrace::On()) doa4::lagtrace::OnPad();  // the latency trace: the pad read
  const doa4::np::FrameInput* in = doa4::np::StagedInput();
  const uint32_t user = ctx.r3.u32;
  const uint32_t state = ctx.r4.u32;
  if (!in) {
    __imp__sub_82792040(ctx, base);
    if (ctx.r3.u32 == 0) {  // ERROR_SUCCESS
      DelayStartWithBack(user, state, base);
      BlockOnlineItem(user, state, base);
      NoteTitlePad(user, state, base);
    }
    return;
  }
  if (user >= uint32_t(doa4::np::kUsers) || !(in->connected & (1u << user))) {
    ctx.r3.u64 = doa4::np::kNotConnected;
    return;
  }
  if (state) {
    rex::memory::store_and_swap<uint32_t>(base + state, doa4::np::CurrentFrame());
    doa4::np::PadToGuest(in->pad[user], base + state + 4);
  }
  ctx.r3.u64 = 0;
  DelayStartWithBack(user, state, base);
  BlockOnlineItem(user, state, base);
  NoteTitlePad(user, state, base);
}

// r3 = user, r4 = flags, r5 = X_INPUT_CAPABILITIES*: a standard wired gamepad
// for a connected user.
REX_HOOK_RAW(sub_82792038) {
  const doa4::np::FrameInput* in = doa4::np::StagedInput();
  if (!in) {
    __imp__sub_82792038(ctx, base);
    return;
  }
  const uint32_t user = ctx.r3.u32;
  const uint32_t caps = ctx.r5.u32;
  if (user >= uint32_t(doa4::np::kUsers) || !(in->connected & (1u << user))) {
    ctx.r3.u64 = doa4::np::kNotConnected;
    return;
  }
  if (caps) {
    uint8_t* p = base + caps;
    std::memset(p, 0, 20);
    p[0] = 1;  // XINPUT_DEVTYPE_GAMEPAD
    p[1] = 1;  // XINPUT_DEVSUBTYPE_GAMEPAD
    doa4::np::Pad all;
    all.buttons = 0xF3FF;
    all.lt = all.rt = 0xFF;
    all.lx = all.ly = all.rx = all.ry = int16_t(0xFFC0);
    doa4::np::PadToGuest(all, p + 4);
    p[16] = p[17] = p[18] = p[19] = 0xFF;  // vibration motors
  }
  ctx.r3.u64 = 0;
}
