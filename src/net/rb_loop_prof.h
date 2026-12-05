// rb_loop_prof.h - 0.3.150 (rollback milestone 3, fast replays): the time of each call the update/draw function
// sub_824F4878 makes, in a SnapTest run. A hook of a callee opens a LoopCallTimer with its return address; only a
// call from sub_824F4878 itself (0x824F4878 <= lr < 0x824F4E90) is timed. rb_snap.cpp sums them per frame and the
// summary lists the largest by kind of frame (first passes, replays, other frames).
#pragma once

#include <chrono>
#include <cstdint>

#include "np_session.h"
#include "rb_snap.h"

namespace doa4::rb {

class LoopCallTimer {
 public:
  LoopCallTimer(uint32_t fn, uint64_t lr)
      : fn_(fn), on_(uint32_t(lr) >= 0x824F4878u && uint32_t(lr) < 0x824F4E90u && np::Active() && SnapActive()) {
    if (on_) t0_ = std::chrono::steady_clock::now();
  }
  ~LoopCallTimer() {
    if (on_) SnapCallTime(fn_, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0_).count());
  }
  LoopCallTimer(const LoopCallTimer&) = delete;
  LoopCallTimer& operator=(const LoopCallTimer&) = delete;

 private:
  uint32_t fn_;
  bool on_;
  std::chrono::steady_clock::time_point t0_{};
};

}  // namespace doa4::rb
