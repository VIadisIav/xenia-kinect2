/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// PsCamDeviceRequest: the kernel side of the Kinect (NUI) camera.
//
// Kinect titles link the NUI runtime statically and talk to the camera through
// one kernel export, PsCamDeviceRequest(request). The request block was
// reverse-engineered from Kinect Adventures (4D5308ED, NUI 2.0.11775):
//
//   +0x00 be32 code
//   +0x10 be32 completion context      (async requests only)
//   +0x14 be32 completion routine      void (*)(request, status, bytes)
//   ... code specific fields ...
//
// A request either completes synchronously (the result is the return value
// and any output is written into the block) or returns STATUS_PENDING and
// later calls the completion routine.
//
// Codes seen in KA:
//   0x00 get state: +0x04 = state. 4 = present and idle (the runtime then
//        runs its start-up sequence), 2 = streaming, 0/1 = absent.
//   0x02 stop streaming.
//   0x05 read frame (async): +0x18 stream (2 colour, 4 depth), +0x1C buffer,
//        +0x20 buffer size, +0x28 pointer to frame info (+0 frame number,
//        +8 be64 capture time in ms: games time gestures by its delta).
//        Depth is 640x480 be16 millimetres (or 11-bit packed, 0x67200
//        bytes, which code 0x1E unpacks). Colour is 640x480 YUV 4:2:2.
//   0x0B legacy calibration (12 doubles, a scale double at +0x68, a 2048
//        entry shift->mm table at +0x70, an offset at +0x1074).
//   0x0D firmware info: +0x04 byte major; >= 5 selects code 0x0E.
//   0x0E calibration in the firmware's own register format.
//   0x0F colour exposure (async), 0x18 frame value->mm table (identity when
//   it fails), 0x19 colour settings, 0x1B start streams (+0x1C bit 0 depth,
//   bit 1 colour), 0x1E unpack an 11-bit depth frame, 0x21, 0x24 status.
//   0x23 colour camera settings (async, 0x5C bytes at +0x1C): the
//        completion reads the applied settings id from +0x18, and every
//        colour frame names the id it was taken with in the byte at +0x2C.
//        The runtime resubmits it from its completion, so it is completed
//        from the worker, never inside the request.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#include "xenia/base/byte_order.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#endif
#include "xenia/base/threading.h"
#include "xenia/cpu/processor.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xboxkrnl/nui_kinect.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_private.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

DEFINE_string(nui_camera, "auto",
              "Kinect sensor: auto (a Kinect for Xbox 360 if one is connected, "
              "else a Kinect for Xbox One, else none), kinect1, kinect2, "
              "synthetic (a test figure, no sensor needed), none.",
              "NUI");
DEFINE_int32(nui_kinect2_pan, 0,
             "Kinect for Xbox One: slide the view sideways, in sensor pixels "
             "(-40 to 40, positive is the sensor's right).",
             "NUI");
DEFINE_double(nui_kinect2_zoom, 1.3,
              "Kinect for Xbox One: virtual step back (1.0 to 1.6). Games see "
              "the player this many times farther away than they stand, which "
              "helps in smaller rooms.",
              "NUI");
DEFINE_string(nui_mic_device, "Xbox NUI Sensor",
              "Microphone used for the Kinect microphone array (the first "
              "capture device whose name contains this text).",
              "NUI");
DEFINE_bool(nui_camera_mirror, false,
            "Mirror camera frames horizontally before the title sees them.",
            "NUI");
DEFINE_bool(nui_camera_log, false, "Log every PsCamDeviceRequest.", "NUI");

namespace xe {
namespace kernel {
namespace xboxkrnl {

namespace {

constexpr X_STATUS kStatusCancelled = 0xC0000120;
constexpr X_STATUS kStatusDeviceNotConnected = 0xC000009D;

constexpr uint32_t kWidth = 640;
constexpr uint32_t kHeight = 480;
constexpr uint32_t kPixels = kWidth * kHeight;

constexpr uint32_t kStreamColor = 2;
constexpr uint32_t kStreamDepth = 4;

constexpr uint32_t kStateIdle = 4;
constexpr uint32_t kStateStreaming = 2;
constexpr uint32_t kStateStopping = 5;

struct PendingRead {
  uint32_t request;
};

class NuiCamera {
 public:
  static NuiCamera* Get() {
    static NuiCamera camera;
    return &camera;
  }

  X_STATUS Request(uint32_t request_ptr);

 private:
  enum class Source { kNone, kSynthetic, kKinect };

  void EnsureStarted();
  void WorkerMain();
  void DeliverPending(uint32_t stream, std::deque<PendingRead>& queue);
  void CompleteRead(uint32_t request_ptr, X_STATUS status, uint32_t bytes,
                    cpu::ThreadState* thread_state);
  void CancelReads();
  bool UpdateFrames();
  void SynthesizeFrames();
  void FillLegacyCalibration(uint8_t* req);

  Memory* memory() { return kernel_state()->memory(); }

  std::mutex mutex_;
  // Guards one-time startup only; never held while guest code runs.
  std::mutex start_mutex_;
  std::deque<PendingRead> depth_reads_;
  std::deque<PendingRead> color_reads_;
  std::deque<PendingRead> settings_reads_;
  uint32_t settings_id_ = 0;
  uint32_t heartbeat_ = 0;
  std::atomic<uint32_t> state_{kStateIdle};
  std::atomic<bool> streaming_{false};
  bool started_ = false;
  Source source_ = Source::kNone;
  object_ref<XHostThread> worker_;

  // Latest frames, host order.
  std::vector<uint16_t> depth_mm_ = std::vector<uint16_t>(kPixels);
  std::vector<uint8_t> rgb_ = std::vector<uint8_t>(kPixels * 3);
  uint32_t depth_frame_ = 0;
  uint32_t color_frame_ = 0;
  uint32_t synthetic_tick_ = 0;
};

void DumpRequest(const char* what, uint32_t request_ptr, const uint8_t* req) {
  if (!cvars::nui_camera_log) {
    return;
  }
  std::string hex;
  for (int i = 0; i < 0x30; i += 4) {
    hex += fmt::format("{:08X} ", xe::load_and_swap<uint32_t>(req + i));
  }
  XELOGI("PsCam {} {:08X}: {}", what, request_ptr, hex);
}

void NuiCamera::EnsureStarted() {
  // Two guest threads open the camera at once (the NUI runtime's own thread
  // and the title's), so this must be serialised: without the lock both can
  // see started_ false, and the second worker overwrites worker_ while the
  // first one is still running. The orphaned worker then completes guest
  // reads on the other worker's ThreadState: two host threads on one guest
  // stack.
  std::lock_guard<std::mutex> start_lock(start_mutex_);
  if (started_) {
    return;
  }
  started_ = true;
  const std::string& mode = cvars::nui_camera;
  if (mode == "none") {
    source_ = Source::kNone;
  } else if (mode == "synthetic") {
    source_ = Source::kSynthetic;
  } else if (KinectCamera::Get()->Start(mode)) {
    source_ = Source::kKinect;
  } else {
    source_ = Source::kNone;
  }
  XELOGI("PsCam: camera source = {}",
         source_ == Source::kKinect
             ? KinectSensorName(KinectCamera::Get()->GetStatus().kind)
         : source_ == Source::kSynthetic ? "synthetic"
                                         : "none");
  if (source_ == Source::kNone) {
    return;
  }
  worker_ = object_ref<XHostThread>(new XHostThread(
      kernel_state(), 128 * 1024, 0,
      [this]() {
        WorkerMain();
        return 0;
      },
      kernel_state()->GetSystemProcess()));
  worker_->set_can_debugger_suspend(true);
  worker_->set_name("NUI Camera");
  worker_->Create();
}

X_STATUS NuiCamera::Request(uint32_t request_ptr) {
  EnsureStarted();
  auto req = memory()->TranslateVirtual<uint8_t*>(request_ptr);
  uint32_t code = xe::load_and_swap<uint32_t>(req);
  DumpRequest("request", request_ptr, req);
  if (source_ == Source::kNone) {
    return kStatusDeviceNotConnected;
  }
  switch (code) {
    case 0x00:
      xe::store_and_swap<uint32_t>(req + 4, state_.load());
      return X_STATUS_SUCCESS;
    case 0x02:
      streaming_ = false;
      CancelReads();
      state_ = kStateIdle;
      return X_STATUS_SUCCESS;
    case 0x05: {
      uint32_t stream = xe::load_and_swap<uint32_t>(req + 0x18);
      std::lock_guard<std::mutex> lock(mutex_);
      if (stream == kStreamDepth) {
        depth_reads_.push_back({request_ptr});
      } else if (stream == kStreamColor) {
        color_reads_.push_back({request_ptr});
      } else {
        XELOGW("PsCam: read from unknown stream {}", stream);
        return X_STATUS_INVALID_PARAMETER;
      }
      return X_STATUS_PENDING;
    }
    case 0x0B:
      FillLegacyCalibration(req);
      return X_STATUS_SUCCESS;
    case 0x0D:
      // Fail so the runtime takes the legacy (0x0B) calibration path, whose
      // fields are plain doubles and a shift->mm table.
      return X_STATUS_NOT_SUPPORTED;
    case 0x0F: {
      // Colour exposure. Complete it at once.
      uint32_t routine = xe::load_and_swap<uint32_t>(req + 0x14);
      if (routine) {
        uint64_t args[] = {request_ptr, X_STATUS_SUCCESS, 0};
        kernel_state()->processor()->Execute(
            XThread::GetCurrentThread()->thread_state(), routine, args,
            xe::countof(args));
      }
      return X_STATUS_SUCCESS;
    }
    case 0x18:
      // No raw->mm table: the runtime then uses an identity table, so depth
      // frames carry millimetres directly.
      return X_STATUS_NOT_SUPPORTED;
    case 0x19:
      std::memset(req + 4, 0, 0x38);
      return X_STATUS_SUCCESS;
    case 0x1B:
      streaming_ = true;
      state_ = kStateStreaming;
      return X_STATUS_SUCCESS;
    case 0x23: {
      std::lock_guard<std::mutex> lock(mutex_);
      settings_reads_.push_back({request_ptr});
      return X_STATUS_PENDING;
    }
    case 0x21:
    case 0x24:
      return X_STATUS_SUCCESS;
    default:
      XELOGW("PsCam: unhandled request code {:02X}", code);
      return X_STATUS_NOT_SUPPORTED;
  }
}

void NuiCamera::FillLegacyCalibration(uint8_t* req) {
  // Twelve registration polynomial coefficients (depth, then colour) and the
  // registration scale are zero: host depth frames are already registered
  // onto the colour picture, so depth pixel (x, y) is colour pixel (x, y).
  std::memset(req + 0x08, 0, 0x68);
  // Shift -> mm, the usual Kinect v1 fit; 0 where the shift is invalid.
  for (uint32_t i = 0; i < 0x800; ++i) {
    double denom = i * -0.0030711016 + 3.3309495161;
    double mm = denom > 0 ? 1000.0 / denom : 0;
    uint16_t v = (mm > 0 && mm < 0x2000) ? static_cast<uint16_t>(mm) : 0;
    xe::store_and_swap<uint16_t>(req + 0x70 + i * 2, v);
  }
  xe::store_and_swap<uint16_t>(req + 0x1074, 0);
}

void NuiCamera::CancelReads() {
  std::deque<PendingRead> reads;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    reads.insert(reads.end(), depth_reads_.begin(), depth_reads_.end());
    reads.insert(reads.end(), color_reads_.begin(), color_reads_.end());
    depth_reads_.clear();
    color_reads_.clear();
  }
  // While the cancelled completions run the device reads as stopping, so the
  // runtime's error path does not restart the streams it is stopping.
  state_ = kStateStopping;
  auto thread_state = XThread::GetCurrentThread()->thread_state();
  for (auto& read : reads) {
    CompleteRead(read.request, kStatusCancelled, 0, thread_state);
  }
}

void NuiCamera::CompleteRead(uint32_t request_ptr, X_STATUS status,
                             uint32_t bytes, cpu::ThreadState* thread_state) {
  auto req = memory()->TranslateVirtual<uint8_t*>(request_ptr);
  uint32_t routine = xe::load_and_swap<uint32_t>(req + 0x14);
  if (!routine) {
    return;
  }
  uint64_t args[] = {request_ptr, status, bytes};
  kernel_state()->processor()->Execute(thread_state, routine, args,
                                       xe::countof(args));
}

void NuiCamera::DeliverPending(uint32_t stream,
                               std::deque<PendingRead>& queue) {
  PendingRead read;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue.empty()) {
      return;
    }
    read = queue.front();
    queue.pop_front();
  }
  auto req = memory()->TranslateVirtual<uint8_t*>(read.request);
  uint32_t buffer = xe::load_and_swap<uint32_t>(req + 0x1C);
  uint32_t size = xe::load_and_swap<uint32_t>(req + 0x20);
  uint32_t info = xe::load_and_swap<uint32_t>(req + 0x28);
  auto out = memory()->TranslateVirtual<uint8_t*>(buffer);
  const bool mirror = cvars::nui_camera_mirror;
  uint32_t bytes = 0;
  uint32_t frame = 0;
  if (stream == kStreamDepth && size >= kPixels * 2) {
    for (uint32_t y = 0; y < kHeight; ++y) {
      for (uint32_t x = 0; x < kWidth; ++x) {
        uint32_t sx = mirror ? kWidth - 1 - x : x;
        uint16_t mm = depth_mm_[y * kWidth + sx];
        if (mm >= 0x2000) {
          mm = 0;
        }
        xe::store_and_swap<uint16_t>(out + (y * kWidth + x) * 2, mm);
      }
    }
    bytes = kPixels * 2;
    frame = depth_frame_;
  } else if (stream == kStreamColor && size >= kPixels * 2) {
    // YUV 4:2:2, UYVY byte order.
    for (uint32_t y = 0; y < kHeight; ++y) {
      for (uint32_t x = 0; x < kWidth; x += 2) {
        uint8_t yuv[2][3];
        for (int k = 0; k < 2; ++k) {
          uint32_t sx = mirror ? kWidth - 1 - (x + k) : x + k;
          const uint8_t* p = &rgb_[(y * kWidth + sx) * 3];
          float r = p[0], g = p[1], b = p[2];
          yuv[k][0] = static_cast<uint8_t>(std::clamp(
              0.257f * r + 0.504f * g + 0.098f * b + 16, 0.f, 255.f));
          yuv[k][1] = static_cast<uint8_t>(std::clamp(
              -0.148f * r - 0.291f * g + 0.439f * b + 128, 0.f, 255.f));
          yuv[k][2] = static_cast<uint8_t>(std::clamp(
              0.439f * r - 0.368f * g - 0.071f * b + 128, 0.f, 255.f));
        }
        uint8_t* o = out + (y * kWidth + x) * 2;
        o[0] = static_cast<uint8_t>((yuv[0][1] + yuv[1][1]) / 2);
        o[1] = yuv[0][0];
        o[2] = static_cast<uint8_t>((yuv[0][2] + yuv[1][2]) / 2);
        o[3] = yuv[1][0];
      }
    }
    bytes = kPixels * 2;
    frame = color_frame_;
  } else if (stream == kStreamColor && size >= kPixels) {
    // Raw Bayer, one byte a pixel, the Kinect 1 sensor's GRBG pattern
    // (Kinect Sports Season Two asks for this instead of UYVY).
    for (uint32_t y = 0; y < kHeight; ++y) {
      for (uint32_t x = 0; x < kWidth; ++x) {
        uint32_t sx = mirror ? kWidth - 1 - x : x;
        const uint8_t* p = &rgb_[(y * kWidth + sx) * 3];
        uint32_t c = (y & 1) ? ((x & 1) ? 1 : 2) : ((x & 1) ? 0 : 1);
        out[y * kWidth + x] = p[c];
      }
    }
    bytes = kPixels;
    frame = color_frame_;
  } else {
    XELOGW("PsCam: stream {} read of {:X} bytes is not a format we make",
           stream, size);
  }
  if (stream == kStreamColor) {
    req[0x2C] = static_cast<uint8_t>(settings_id_);
  }
  if (info) {
    auto info_ptr = memory()->TranslateVirtual<uint8_t*>(info);
    xe::store_and_swap<uint32_t>(info_ptr, frame);
    // +8: the capture time in milliseconds. The runtime copies it into the
    // image and skeleton frames' liTimeStamp, and games time gestures by
    // its delta (Kinect Sports Season Two skips every gesture update while
    // the delta is 0).
    xe::store_and_swap<uint64_t>(
        info_ptr + 8,
        static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count()));
  }
  // This thread's own ThreadState, not worker_'s: guest code must never run
  // on a ThreadState another host thread is using.
  CompleteRead(read.request,
               bytes ? X_STATUS_SUCCESS : X_STATUS_INVALID_PARAMETER, bytes,
               XThread::GetCurrentThread()->thread_state());
}

// Keys of the test figure. Only read while Xenia's window has the focus.
static bool FigureKey(int vk) {
#if XE_PLATFORM_WIN32
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid == GetCurrentProcessId() && (GetAsyncKeyState(vk) & 0x8000) != 0;
#else
  (void)vk;
  return false;
#endif
}

// The mouse over Xenia's window, 0..1 from its top left, while the right
// button is held.
static bool FigurePointer(float& u, float& v) {
#if XE_PLATFORM_WIN32
  if (!FigureKey(VK_RBUTTON)) {
    return false;
  }
  HWND window = GetForegroundWindow();
  POINT p;
  RECT r;
  if (!GetCursorPos(&p) || !ScreenToClient(window, &p) ||
      !GetClientRect(window, &r) || r.right <= 0 || r.bottom <= 0) {
    return false;
  }
  u = std::clamp(static_cast<float>(p.x) / r.right, 0.0f, 1.0f);
  v = std::clamp(static_cast<float>(p.y) / r.bottom, 0.0f, 1.0f);
  return true;
#else
  u = v = 0.5f;
  return true;
#endif
}

namespace {
struct FigurePoint {
  float x, y, z;
};
// Arm joints are given for either arm: x is outward from the body (negative
// crosses it), y is up from the camera, z is negative towards the camera.
struct FigurePose {
  FigurePoint er, hr, el, hl;  // right elbow and hand, left elbow and hand
  FigurePoint knee, foot;      // right leg
  float lift, crouch;
};
}  // namespace

void NuiCamera::SynthesizeFrames() {
  // A person in front of a wall and a floor, posed from the keyboard and the
  // mouse. The room starts empty.
  //   M walk in / leave     V back to the centre    A/D step left/right
  //   W/S closer/farther    right mouse button: right hand follows the mouse
  //   1 draw sword          left mouse button or J: slice (alternating)
  //   2 draw bow            F hold to aim, release to shoot (K: depth variant)
  //   3 draw throwing stars G throw
  //   Q hold to block (O: wider)  H: wider magic mode       E kick                  R hold for magic mode
  //   T/5/6 thunder push steps, 8 all at once, 7 hands apart        Y lightning storm       Space jump (earthquake)
  //   C crouch              N/B/U/I left hand swipes
  static bool inside = false;
  static float away = 1.0f;  // 0 in place, 1 gone
  static float pos_x = 0.0f, pos_z = 2.9f;
  static float point_u = 0.5f, point_v = 0.5f;
  static uint32_t seed = 12345;
  float t = synthetic_tick_++ / 30.0f;

  static bool was_down[256] = {};
  auto pressed = [&](int vk) {
    const bool down = FigureKey(vk);
    const bool edge = down && !was_down[vk];
    was_down[vk] = down;
    return edge;
  };

  if (pressed('M')) {
    inside = !inside;
    XELOGI("PsCam: test figure {}", inside ? "walks in" : "leaves");
  }
  away = std::clamp(away + (inside ? -0.01f : 0.01f), 0.0f, 1.0f);
  // The player faces the camera: their right is the image's left.
  if (FigureKey('A')) pos_x += 0.04f;
  if (FigureKey('D')) pos_x -= 0.04f;
  if (FigureKey('W')) pos_z -= 0.03f;
  if (FigureKey('S')) pos_z += 0.03f;
  if (FigureKey('V')) {
    pos_x = 0.0f;
    pos_z = 2.9f;
  }
  pos_x = std::clamp(pos_x, -1.0f, 1.0f);
  pos_z = std::clamp(pos_z, 1.5f, 3.4f);

  const FigurePose rest{{0.31f, 0.21f, 0},     {0.39f, -0.02f, -0.03f},
                        {0.31f, 0.21f, 0},     {0.39f, -0.02f, -0.03f},
                        {0.12f, -0.42f, 0},    {0.15f, -0.84f, 0},
                        0.0f,                  0.0f};
  auto right = [](FigurePose p, FigurePoint e, FigurePoint h) {
    p.er = e;
    p.hr = h;
    return p;
  };
  auto left = [](FigurePose p, FigurePoint e, FigurePoint h) {
    p.el = e;
    p.hl = h;
    return p;
  };
  auto both = [&](FigurePoint e, FigurePoint h) {
    return left(right(rest, e, h), e, h);
  };

  // Reaching back: the hand goes beside the head rather than against it,
  // because a hand touching the head is lost by the tracker.
  const FigurePose sword = right(rest, {0.42f, 0.62f, 0.04f},
                                 {0.25f, 0.69f, 0.24f});
  const FigurePose bow = left(rest, {0.42f, 0.62f, 0.04f},
                              {0.25f, 0.69f, 0.24f});
  // The hand rises from the belt to the head with the elbow bent, as in the
  // game's picture: belt, halfway, head.
  const FigurePose draw_belt_r = right(rest, {0.28f, 0.16f, -0.02f},
                                       {0.20f, 0.10f, -0.06f});
  const FigurePose draw_mid_r = right(rest, {0.38f, 0.40f, 0.00f},
                                      {0.26f, 0.42f, 0.12f});
  const FigurePose draw_belt_l = left(rest, {0.28f, 0.16f, -0.02f},
                                      {0.20f, 0.10f, -0.06f});
  const FigurePose draw_mid_l = left(rest, {0.38f, 0.40f, 0.00f},
                                     {0.26f, 0.42f, 0.12f});
  const FigurePose stars = both({0.45f, 0.45f, 0}, {0.72f, 0.45f, 0});
  const FigurePose slice_out = right(rest, {0.45f, 0.45f, -0.10f},
                                     {0.70f, 0.45f, -0.15f});
  const FigurePose slice_mid = right(rest, {0.22f, 0.42f, -0.28f},
                                     {0.20f, 0.42f, -0.55f});
  const FigurePose slice_in = right(rest, {0.03f, 0.37f, -0.26f},
                                    {-0.28f, 0.38f, -0.36f});
  // Swipes follow the tutorial picture: the arm hangs and the hand sweeps
  // across the front of the body at waist height. The chest-height pair is a
  // fallback in case the game wants a higher hand.
  const FigurePose swipe_out = left(rest, {0.30f, 0.20f, -0.20f},
                                    {0.46f, 0.12f, -0.26f});
  const FigurePose swipe_in = left(rest, {0.10f, 0.18f, -0.22f},
                                   {-0.36f, 0.12f, -0.30f});
  const FigurePose swipe_hi_out = left(rest, {0.40f, 0.40f, -0.30f},
                                       {0.62f, 0.42f, -0.42f});
  const FigurePose swipe_hi_in = left(rest, {0.15f, 0.38f, -0.30f},
                                      {-0.30f, 0.42f, -0.42f});
  const FigurePose throw_from = right(rest, {0.36f, 0.50f, 0.10f},
                                      {0.30f, 0.56f, 0.12f});
  const FigurePose throw_to = right(rest, {0.30f, 0.44f, -0.34f},
                                    {0.26f, 0.42f, -0.70f});
  // K: the first version, the left arm pointing at the sensor and the right
  // hand pulling back away from it.
  const FigurePose aim_depth =
      left(right(rest, {0.25f, 0.34f, -0.22f}, {-0.02f, 0.44f, -0.46f}),
           {0.22f, 0.44f, -0.28f}, {0.20f, 0.45f, -0.56f});
  const FigurePose shot_depth =
      right(aim_depth, {0.50f, 0.45f, 0.12f}, {0.14f, 0.48f, 0.10f});
  // F: as in the game's picture. The left arm is held straight out to the
  // side at chest height; the right fist starts in front of the chest and is
  // pulled across to the right shoulder.
  const FigurePose aim =
      left(right(rest, {0.18f, 0.38f, -0.20f}, {-0.10f, 0.45f, -0.30f}),
           {0.30f, 0.48f, -0.14f}, {0.52f, 0.49f, -0.20f});
  const FigurePose shot =
      right(aim, {0.40f, 0.46f, -0.08f}, {0.24f, 0.51f, -0.06f});
  // Block: hands together above the head, a little in front of it so they
  // do not merge with it. O holds a wider variant.
  const FigurePose block = both({0.30f, 0.80f, -0.06f}, {0.07f, 0.94f, -0.12f});
  const FigurePose block_wide = both({0.34f, 0.84f, -0.08f},
                                     {0.12f, 0.98f, -0.14f});
  // Magic mode: hands together in front of the chest. H holds a variant with
  // the hands a little further apart, which the tracker sees more reliably.
  const FigurePose magic = both({0.30f, 0.22f, -0.08f}, {0.07f, 0.36f, -0.30f});
  const FigurePose magic_wide = both({0.32f, 0.22f, -0.08f},
                                     {0.11f, 0.36f, -0.30f});
  // The game's push tutorial shows two poses: fists a little apart in front
  // of the chest, then fists at shoulder height, apart.
  const FigurePose spell_a = both({0.30f, 0.30f, -0.16f}, {0.09f, 0.36f, -0.32f});
  const FigurePose spell_b = both({0.30f, 0.46f, -0.14f}, {0.20f, 0.52f, -0.30f});
  // The tracker loses a hand that touches the other one, so the push starts
  // and ends with the hands a shoulder width apart.
  const FigurePose push_ready = both({0.30f, 0.34f, -0.12f},
                                     {0.20f, 0.40f, -0.30f});
  const FigurePose push = both({0.26f, 0.40f, -0.40f}, {0.20f, 0.42f, -0.74f});
  // The same push straight from the hands-together pose of magic mode.
  const FigurePose push_mid = both({0.20f, 0.36f, -0.26f},
                                   {0.10f, 0.38f, -0.50f});
  // Fists at shoulder height, as in the game's picture.
  const FigurePose punch_ready = both({0.30f, 0.50f, -0.10f},
                                      {0.20f, 0.54f, -0.26f});
  const FigurePose punch_end = both({0.26f, 0.52f, -0.36f},
                                    {0.20f, 0.54f, -0.66f});
  const FigurePose push_end = both({0.24f, 0.40f, -0.40f},
                                   {0.15f, 0.42f, -0.74f});
  const FigurePose sky = right(rest, {0.33f, 0.62f, -0.10f},
                               {0.30f, 0.88f, -0.18f});
  const FigurePose strike = right(rest, {0.28f, 0.22f, -0.22f},
                                  {0.18f, 0.08f, -0.48f});
  FigurePose knee_up = rest;
  knee_up.knee = {0.12f, -0.22f, -0.38f};
  knee_up.foot = {0.12f, -0.56f, -0.30f};
  FigurePose kick = rest;
  kick.knee = {0.12f, -0.22f, -0.46f};
  kick.foot = {0.12f, -0.24f, -0.98f};
  FigurePose dip = rest;
  dip.crouch = 0.6f;
  FigurePose air = rest;
  air.lift = 0.32f;

  // A timed gesture: each step moves to its pose over so many frames.
  struct Step {
    FigurePose pose;
    int frames;
  };
  static std::vector<Step> script;
  static size_t step = 0;
  static int frame = 0;
  static FigurePose now = rest, from = rest;
  auto play = [&](std::vector<Step> steps, const char* name = "gesture") {
    XELOGI("PsCam: gesture {}", name);
    script = std::move(steps);
    step = 0;
    frame = 0;
    from = now;
  };
  static bool slice_back = false;
  const bool click = pressed(0x01);
  const bool slice_key = pressed('J');
  if (click || slice_key) {
    const FigurePose& s0 = slice_back ? slice_in : slice_out;
    const FigurePose& s1 = slice_back ? slice_out : slice_in;
    slice_back = !slice_back;
    play({{s0, 8}, {slice_mid, 3}, {s1, 3}, {s1, 6}});
  }
  // Left hand swipes for the menus and the tutorial. N sweeps across the
  // body and B back outwards, both at waist height; U and I do the same at
  // chest height.
  if (pressed('N')) {
    play({{swipe_out, 10}, {swipe_out, 8}, {swipe_in, 6}, {swipe_in, 12}},
         "swipe N (waist, across)");
  }
  if (pressed('B')) {
    play({{swipe_in, 10}, {swipe_in, 8}, {swipe_out, 6}, {swipe_out, 12}},
         "swipe B (waist, outwards)");
  }
  if (pressed('U')) {
    play({{swipe_hi_out, 10}, {swipe_hi_out, 8}, {swipe_hi_in, 6},
          {swipe_hi_in, 12}},
         "swipe U (chest, across)");
  }
  if (pressed('I')) {
    play({{swipe_hi_in, 10}, {swipe_hi_in, 8}, {swipe_hi_out, 6},
          {swipe_hi_out, 12}},
         "swipe I (chest, outwards)");
  }
  if (pressed('1')) {
    play({{rest, 6}, {draw_belt_r, 4}, {draw_mid_r, 5}, {sword, 5},
          {sword, 10}, {draw_belt_r, 6}, {draw_mid_r, 5}, {sword, 5},
          {sword, 24}},
         "draw sword");
  }
  if (pressed('2')) {
    play({{rest, 6}, {draw_belt_l, 4}, {draw_mid_l, 5}, {bow, 5},
          {bow, 10}, {draw_belt_l, 6}, {draw_mid_l, 5}, {bow, 5},
          {bow, 24}},
         "draw bow");
  }
  if (pressed('3')) play({{rest, 8}, {rest, 4}, {stars, 10}, {stars, 24}});
  if (pressed('G')) {
    play({{throw_from, 10}, {throw_from, 6}, {throw_to, 3}, {throw_to, 14}});
  }
  if (pressed('E')) {
    play({{rest, 4}, {knee_up, 6}, {kick, 3}, {kick, 12}, {knee_up, 6}});
  }
  if (pressed('T')) {
    play({{magic, 8}, {magic, 4}, {push_mid, 3}, {push_end, 3}, {push_end, 18}},
         "thunder push T (from hands together)");
  }
  // Thunder push, step by step: hold R for magic mode, then T for the first
  // pose of the game's picture, 5 for the second, 6 to push forward from it.
  // 8 does all three at once; 7 is the hands-apart waist-high push.
  if (pressed('T')) {
    play({{spell_a, 8}, {spell_a, 40}}, "push step T (fists at chest)");
  }
  if (pressed('5')) {
    play({{spell_b, 8}, {spell_b, 40}}, "push step 5 (fists at shoulders)");
  }
  if (pressed('6')) {
    play({{punch_end, 4}, {punch_end, 20}}, "push step 6 (forward)");
  }
  if (pressed('8')) {
    play({{spell_a, 10}, {spell_a, 8}, {spell_b, 8}, {spell_b, 6},
          {punch_end, 4}, {punch_end, 20}},
         "thunder push 8 (all steps)");
  }
  if (pressed('7')) {
    play({{magic, 6}, {push_ready, 8}, {push_ready, 4}, {push, 4}, {push, 16}},
         "thunder push 7 (hands apart)");
  }
  if (pressed('Y')) play({{sky, 10}, {sky, 15}, {strike, 8}, {strike, 8}});
  if (pressed(0x20)) play({{dip, 6}, {air, 5}, {air, 4}, {dip, 5}});
  // F aims and shoots like the game's picture; K is the depth variant.
  const bool aim_f = FigureKey('F');
  const bool aim_k = FigureKey('K');
  const bool aiming = aim_f || aim_k;
  static int was_aiming = 0;  // 1 for F, 2 for K
  if (was_aiming && !aiming) {
    if (was_aiming == 1) {
      play({{shot, 2}, {shot, 10}}, "shoot F (pull across)");
    } else {
      play({{shot_depth, 2}, {shot_depth, 10}}, "shoot K (pull back)");
    }
  }
  was_aiming = aim_f ? 1 : (aim_k ? 2 : 0);

  // Poses between two others, joint by joint.
  auto blend = [](const FigurePose& a, const FigurePose& b, float s) {
    FigurePose r;
    const float* pa = &a.er.x;
    const float* pb = &b.er.x;
    float* pr = &r.er.x;
    for (size_t i = 0; i < sizeof(FigurePose) / sizeof(float); ++i) {
      pr[i] = pa[i] + (pb[i] - pa[i]) * s;
    }
    return r;
  };

  float u = 0.0f, v = 0.0f;
  const bool pointing = FigurePointer(u, v);
  if (pointing) {
    point_u += (u - point_u) * 0.35f;
    point_v += (v - point_v) * 0.35f;
  }

  // A gesture that is playing wins over Q, R and C held down, so T, Y and the
  // others work from magic mode or a block.
  const bool playing = step < script.size();
  const bool holding = aiming || pointing ||
                       (!playing && (FigureKey('Q') || FigureKey('O') ||
                                     FigureKey('R') || FigureKey('H') ||
                                     FigureKey('C')));
  if (holding) {
    FigurePose want = rest;
    if (aiming) {
      want = aim_k && !aim_f ? aim_depth : aim;
    } else if (FigureKey('Q')) {
      want = block;
    } else if (FigureKey('O')) {
      want = block_wide;
    } else if (FigureKey('R')) {
      want = magic;
    } else if (FigureKey('H')) {
      want = magic_wide;
    } else if (pointing) {
      // Offsets from the right shoulder; outward is the screen's right.
      const FigurePoint hand{-0.16f + 0.80f * point_u,
                             0.75f - 0.65f * point_v, -0.48f};
      const FigurePoint elbow{(0.19f + hand.x) * 0.5f + 0.06f,
                              (0.45f + hand.y) * 0.5f - 0.10f, -0.22f};
      want = right(rest, elbow, hand);
    }
    if (FigureKey('C')) {
      want.crouch = 1.0f;
    }
    now = blend(now, want, aiming ? 0.65f : 0.3f);
    script.clear();
  } else if (step < script.size()) {
    ++frame;
    now = blend(from, script[step].pose,
                std::min(1.0f, frame / float(script[step].frames)));
    if (frame >= script[step].frames) {
      from = script[step].pose;
      ++step;
      frame = 0;
    }
  } else {
    now = blend(now, rest, 0.25f);
  }

  const float fx = 525.0f;
  const float kFloor = -0.9f;  // metres below the camera
  for (uint32_t y = 0; y < kHeight; ++y) {
    float mm = 3800.0f;
    float dy = static_cast<float>(y) - 240.0f;
    if (dy > 1.0f) {
      mm = std::min(mm, -kFloor * 1000.0f * fx / dy);
    }
    uint8_t shade = static_cast<uint8_t>(60 + (y * 80) / kHeight);
    for (uint32_t x = 0; x < kWidth; ++x) {
      depth_mm_[y * kWidth + x] = static_cast<uint16_t>(mm);
      uint8_t* p = &rgb_[(y * kWidth + x) * 3];
      p[0] = p[1] = p[2] = shade;
    }
  }

  struct P {
    float x, y, z;
  };
  // A rounded limb from a to b, radius r (metres). x is the image's right,
  // y is up from the camera, z is added to the figure's distance.
  auto limb = [&](P a, P b, float r) {
    const float za = pos_z + a.z, zb = pos_z + b.z;
    const float ax = 320.0f + (pos_x + away * 2.5f + a.x) * fx / za;
    const float ay = 240.0f - a.y * fx / za;
    const float bx = 320.0f + (pos_x + away * 2.5f + b.x) * fx / zb;
    const float by = 240.0f - b.y * fx / zb;
    const float reach = r * fx / std::min(za, zb) + 1.0f;
    const int x0 = std::max(0, static_cast<int>(std::min(ax, bx) - reach));
    const int x1 = std::min(static_cast<int>(kWidth) - 1,
                            static_cast<int>(std::max(ax, bx) + reach));
    const int y0 = std::max(0, static_cast<int>(std::min(ay, by) - reach));
    const int y1 = std::min(static_cast<int>(kHeight) - 1,
                            static_cast<int>(std::max(ay, by) + reach));
    const float vx = bx - ax, vy = by - ay;
    const float len2 = vx * vx + vy * vy;
    for (int y = y0; y <= y1; ++y) {
      for (int x = x0; x <= x1; ++x) {
        float s = len2 > 0 ? ((x - ax) * vx + (y - ay) * vy) / len2 : 0.0f;
        s = std::clamp(s, 0.0f, 1.0f);
        const float z = za + (zb - za) * s;
        const float d = std::hypot(x - ax - vx * s, y - ay - vy * s) * z / fx;
        if (d > r) {
          continue;
        }
        const uint16_t mm =
            static_cast<uint16_t>((z - std::sqrt(r * r - d * d)) * 1000.0f);
        const uint32_t i = y * kWidth + x;
        if (mm < depth_mm_[i]) {
          depth_mm_[i] = mm;
          rgb_[i * 3] = 200;
          rgb_[i * 3 + 1] = 150;
          rgb_[i * 3 + 2] = 120;
        }
      }
    }
  };

  // Legs swing while walking in or out.
  const bool walking = away > 0.0f && away < 1.0f;
  const float stride = walking ? std::sin(t * 8.0f) * 0.2f : 0.0f;
  const float lift = now.lift;
  const float drop = lift - now.crouch * 0.3f;
  const float sway = std::sin(t * 1.5f) * 0.015f;
  // Head, neck, torso, hips.
  limb({sway, 0.68f + drop, 0}, {sway, 0.65f + drop, 0}, 0.11f);
  limb({sway, 0.56f + drop, 0}, {sway, 0.50f + drop, 0}, 0.055f);
  limb({sway, 0.38f + drop, 0}, {0, 0.08f + drop, 0}, 0.15f);
  limb({-0.09f, 0.45f + drop, 0}, {0.09f, 0.45f + drop, 0}, 0.09f);
  limb({-0.08f, 0.04f + drop, 0}, {0.08f, 0.04f + drop, 0}, 0.11f);
  // Legs. The right one (image left) can kick.
  for (float side : {-1.0f, 1.0f}) {
    P hip{side * 0.10f, 0.0f + drop, 0};
    P foot{side * (0.15f + stride * 0.5f), kFloor + 0.06f + lift, 0};
    P knee{side * 0.13f, (hip.y + foot.y) * 0.5f, -now.crouch * 0.25f};
    if (side < 0) {
      knee.x += side * (now.knee.x - rest.knee.x);
      knee.y += now.knee.y - rest.knee.y;
      knee.z += now.knee.z;
      foot.y += now.foot.y - rest.foot.y;
      foot.z += now.foot.z;
    }
    limb(hip, knee, 0.075f);
    limb(knee, foot, 0.06f);
    limb(foot, {foot.x, foot.y - 0.02f, foot.z - 0.12f}, 0.045f);
  }
  auto arm = [&](float side, const FigurePoint& e, const FigurePoint& h) {
    const P shoulder{side * 0.19f, 0.45f + drop, 0};
    const P elbow{side * e.x, e.y + drop, e.z};
    const P hand{side * h.x, h.y + drop, h.z};
    limb(shoulder, elbow, 0.055f);
    limb(elbow, hand, 0.042f);
    limb(hand, hand, 0.06f);
  };
  arm(-1.0f, now.er, now.hr);
  arm(1.0f, now.el, now.hl);

  // Sensor-like noise: depth jitter growing with distance, ragged edges and
  // a few holes, as a real Kinect picture has.
  auto random = [&]() {
    seed = seed * 1664525u + 1013904223u;
    return seed >> 16;
  };
  for (uint32_t i = 0; i < kPixels; ++i) {
    const int d = depth_mm_[i];
    const int amp = 1 + d * d / 1500000;
    int v = d + static_cast<int>(random() % (2 * amp + 1)) - amp;
    const uint32_t x = i % kWidth;
    const bool edge = x > 0 && x + 1 < kWidth &&
                      std::abs(d - static_cast<int>(depth_mm_[i + 1])) > 300;
    if ((edge && random() % 2) || random() % 500 == 0) {
      v = 0;
    }
    depth_mm_[i] = static_cast<uint16_t>(v);
    const int n = static_cast<int>(random() % 7) - 3;
    for (int c = 0; c < 3; ++c) {
      rgb_[i * 3 + c] =
          static_cast<uint8_t>(std::clamp(rgb_[i * 3 + c] + n, 0, 255));
    }
  }

  ++depth_frame_;
  ++color_frame_;
}

bool NuiCamera::UpdateFrames() {
  if (source_ == Source::kKinect) {
    if (!KinectCamera::Get()->Read(depth_mm_.data(), rgb_.data(),
                                   &depth_frame_)) {
      return false;
    }
    color_frame_ = depth_frame_;
    return true;
  }
  SynthesizeFrames();
  return true;
}

void NuiCamera::WorkerMain() {
  using clock = std::chrono::steady_clock;
  auto next = clock::now();
  while (true) {
    next += std::chrono::microseconds(33333);
    auto now = clock::now();
    if (next > now) {
      xe::threading::Sleep(
          std::chrono::duration_cast<std::chrono::milliseconds>(next - now));
    } else {
      next = now;
    }
    if (cvars::nui_camera_log && ++heartbeat_ % 150 == 0) {
      std::lock_guard<std::mutex> lock(mutex_);
      XELOGI("PsCam: worker alive, streaming {}, reads {} depth {} colour",
             streaming_.load(), depth_reads_.size(), color_reads_.size());
    }
    std::deque<PendingRead> settings;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      settings.swap(settings_reads_);
    }
    for (auto& read : settings) {
      auto req = memory()->TranslateVirtual<uint8_t*>(read.request);
      // Ids stay in 1..255: the runtime keeps them as a byte and starts
      // from id - 1.
      settings_id_ = settings_id_ % 255 + 1;
      xe::store_and_swap<uint32_t>(req + 0x18, settings_id_);
      if (cvars::nui_camera_log) {
        XELOGI("PsCam: colour settings {:08X} applied as id {}", read.request,
               settings_id_);
      }
      CompleteRead(read.request, X_STATUS_SUCCESS, 0,
                   XThread::GetCurrentThread()->thread_state());
      if (cvars::nui_camera_log) {
        XELOGI("PsCam: colour settings completion returned");
      }
    }
    if (!streaming_) {
      continue;
    }
    bool have_depth, have_color;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      have_depth = !depth_reads_.empty();
      have_color = !color_reads_.empty();
    }
    if (!have_depth && !have_color) {
      continue;
    }
    if (!UpdateFrames()) {
      continue;
    }
    DeliverPending(kStreamDepth, depth_reads_);
    DeliverPending(kStreamColor, color_reads_);
  }
}

}  // namespace

// Whether the emulated Kinect has a camera behind it (XamNuiGetDeviceStatus).
bool NuiCameraAvailable() {
  const std::string& mode = cvars::nui_camera;
  if (mode == "none") {
    return false;
  }
  if (mode == "synthetic") {
    return true;
  }
  return KinectCamera::Get()->Start(mode);
}

dword_result_t PsCamDeviceRequest_entry(dword_t request_ptr) {
  return NuiCamera::Get()->Request(request_ptr);
}
DECLARE_XBOXKRNL_EXPORT1(PsCamDeviceRequest, kNone, kImplemented);

// The microphone array and the tilt motor ("Detroit"). Kinect Adventures does
// not call these directly; XAM's NUI functions do.
dword_result_t McaDeviceRequest_entry(dword_t request_ptr) {
  XELOGD("McaDeviceRequest({:08X})", static_cast<uint32_t>(request_ptr));
  return X_STATUS_NOT_SUPPORTED;
}
DECLARE_XBOXKRNL_EXPORT1(McaDeviceRequest, kNone, kStub);

dword_result_t DetroitDeviceRequest_entry(dword_t request_ptr) {
  XELOGD("DetroitDeviceRequest({:08X})", static_cast<uint32_t>(request_ptr));
  return X_STATUS_NOT_SUPPORTED;
}
DECLARE_XBOXKRNL_EXPORT1(DetroitDeviceRequest, kNone, kStub);

dword_result_t EtxProducerUnregister_entry(dword_t producer) {
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(EtxProducerUnregister, kNone, kStub);

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

DECLARE_XBOXKRNL_EMPTY_REGISTER_EXPORTS(NuiCamera);
