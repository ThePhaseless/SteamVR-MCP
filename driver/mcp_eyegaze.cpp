// OpenVR driver that gives ALVR's HMD (device 0) an /eyetracking component fed by SteamVR-MCP.
// vrclient advertises XR_EXT_eye_gaze_interaction only from device 0, and stock ALVR 21 creates no
// /eyetracking, so this driver attaches one to ALVR's container and reads gaze datagrams from
// <driver dir>/gaze.sock. The wire format must equal src/eye_gaze.rs.
// It also turns ALVR's Custom controllers (src/setup.rs controller_values) into whole Steam Frame controllers: ALVR
// has no component for their view, menu, x, y, D-pad and bumpers, and gives both hands one render model.
// Built by build.rs without libstdc++: no new, no exceptions, no std library, and no scanf or
// strto* (they pull in GLIBC_2.38 __isoc23_* symbols the SteamVR runtime may lack).
#include <openvr_driver.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
using namespace vr;

struct Packet {
  uint32_t magic;
  uint32_t tracked;
  float dir[3]; // unit vector in head space: -Z forward, +Y up, +X right
};
static_assert(sizeof(Packet) == 20, "wire format is 20 bytes");
static const uint32_t kMagic = 0x3147434D; // "MCG1" little-endian

struct FramePacket {
  uint32_t magic;
  uint32_t inputs; // bit 2 * i is kFrameInputs[i]'s click, 2 * i + 1 its touch
};
static_assert(sizeof(FramePacket) == 8, "wire format is 8 bytes");
static const uint32_t kFrameMagic = 0x3146434D; // "MCF1" little-endian

enum { kLeft, kRight };
struct FrameInput {
  int hand;
  const char *click;
  const char *touch;
};
static const FrameInput kFrameInputs[] = {
  {kLeft, "/input/view/click", "/input/view/touch"},
  {kLeft, "/input/dpad_up/click", "/input/dpad_up/touch"},
  {kLeft, "/input/dpad_down/click", "/input/dpad_down/touch"},
  {kLeft, "/input/dpad_left/click", "/input/dpad_left/touch"},
  {kLeft, "/input/dpad_right/click", "/input/dpad_right/touch"},
  {kLeft, "/input/bumper/click", "/input/bumper/touch"},
  {kRight, "/input/menu/click", "/input/menu/touch"},
  {kRight, "/input/x/click", "/input/x/touch"},
  {kRight, "/input/y/click", "/input/y/touch"},
  {kRight, "/input/bumper/click", "/input/bumper/touch"},
};
static const int kFrameInputCount = sizeof kFrameInputs / sizeof kFrameInputs[0];
static const char kFrameSerial[] = "SteamVR-MCP Frame Controller"; // ALVR appends _Left or _Right

// The right controller's poses, from SteamVR's frame_controller_right.json: origin, then sin and cos of its turn about
// X (the only axis these turn about). vrserver derives the poses once, at activation, from the render model, and ALVR
// activates both hands with the left one; a driver that creates such a default pose gets to update it.
// shortcut: /pose/base keeps the left model's, 4.8 mm off; add it if a test looks at the controller's base
struct FramePose {
  const char *path;
  float x, y, z, s, c;
};
static const FramePose kRightPoses[] = {
  {"/pose/tip", -0.012694f, -0.02522f, 0.020687f, -0.6427876f, 0.7660444f},
  {"/pose/openxr_aim", -0.012694f, -0.02522f, 0.020687f, -0.6427876f, 0.7660444f},
  {"/pose/openxr_grip", 0.003117f, -0.004277f, 0.099501f, 0.0490084f, 0.9987984f},
  {"/pose/handgrip", 0.003117f, -0.004277f, 0.099501f, 0.0490084f, 0.9987984f},
  {"/pose/grip", 0.003117f, -0.004277f, 0.099501f, 0.0490084f, 0.9987984f},
  {"/pose/openxr_handmodel", 0.01125f, -0.00182941f, 0.1019482f, -0.6347305f, 0.7727336f},
};

static void drv_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void drv_log(const char *fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  VRDriverLog()->Log(buf);
}

static double now_s() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

extern "C" __attribute__((visibility("default"))) void *HmdDriverFactory(const char *name, int *ret);

class Provider : public IServerTrackedDeviceProvider {
  int fd = -1;
  sockaddr_un addr = {};
  bool attached = false;
  bool gaze_off = false; // another driver owns /eyetracking
  bool active = false; // the last update sent was an active sample
  VRInputComponentHandle_t h = k_ulInvalidInputComponentHandle;
  double last_packet = 0;
  int last_err = VRInputError_None;

  VRInputComponentHandle_t frame_h[2 * kFrameInputCount] = {};
  bool frame_ready[2] = {};  // the hand's components exist
  uint32_t frame_sent = 0;   // the inputs SteamVR has as pressed or touched
  double last_frame_packet = 0;

  void attach_frame(int hand, PropertyContainerHandle_t c) {
    int input_err = VRInputError_None, pose_err = VRInputError_None;
    for (int i = 0; i < kFrameInputCount; i++) {
      if (kFrameInputs[i].hand != hand) continue;
      EVRInputError e = VRDriverInput()->CreateBooleanComponent(c, kFrameInputs[i].click, &frame_h[2 * i]);
      if (e != VRInputError_None) input_err = e;
      e = VRDriverInput()->CreateBooleanComponent(c, kFrameInputs[i].touch, &frame_h[2 * i + 1]);
      if (e != VRInputError_None) input_err = e;
    }
    if (hand == kRight) {
      VRProperties()->SetStringProperty(c, Prop_RenderModelName_String, "{frame_controller}frame_controller_right");
      for (const FramePose &p : kRightPoses) {
        VRInputComponentHandle_t ph = k_ulInvalidInputComponentHandle;
        EVRInputError e = VRDriverInput()->CreatePoseComponent(c, p.path, &ph);
        HmdMatrix34_t m = {{{1, 0, 0, p.x}, {0, p.c, -p.s, p.y}, {0, p.s, p.c, p.z}}};
        if (e == VRInputError_None) e = VRDriverInput()->UpdatePoseComponent(ph, &m, 0);
        if (e != VRInputError_None) pose_err = e;
      }
    }
    frame_ready[hand] = true; // also after an error: a retry every frame would fail the same way
    drv_log("Steam Frame %s controller attached, input err %d, pose err %d", hand == kLeft ? "left" : "right", input_err, pose_err);
  }

  // ALVR adds its controllers some time after the HMD, so look until both are found.
  void find_frame_controllers() {
    for (uint32_t i = 1; i < k_unMaxTrackedDeviceCount && !(frame_ready[kLeft] && frame_ready[kRight]); i++) {
      PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(i);
      if (c == k_ulInvalidPropertyContainer) continue;
      char type[64] = {}, serial[128] = {};
      // ALVR sets the controller type last, so the other properties are there once it reads right
      VRProperties()->GetStringProperty(c, Prop_ControllerType_String, type, sizeof type);
      if (strcmp(type, "frame_controller") != 0) continue;
      VRProperties()->GetStringProperty(c, Prop_SerialNumber_String, serial, sizeof serial);
      size_t n = sizeof kFrameSerial - 1;
      if (strncmp(serial, kFrameSerial, n) != 0) continue;
      int hand = !strcmp(serial + n, "_Left") ? kLeft : !strcmp(serial + n, "_Right") ? kRight : -1;
      if (hand >= 0 && !frame_ready[hand]) attach_frame(hand, c);
    }
  }

  void send_frame_inputs(uint32_t inputs) {
    for (int b = 0; b < 2 * kFrameInputCount; b++) {
      uint32_t bit = 1u << b;
      if (!((inputs ^ frame_sent) & bit) || !frame_ready[kFrameInputs[b / 2].hand]) continue;
      VRDriverInput()->UpdateBooleanComponent(frame_h[b], (inputs & bit) != 0, 0);
      frame_sent ^= bit;
    }
  }

  void close_socket() {
    if (fd < 0) return;
    close(fd);
    unlink(addr.sun_path);
    fd = -1;
  }

  void update(const VREyeTrackingData_t &d) {
    EVRInputError e = VRDriverInput()->UpdateEyeTrackingComponent(h, &d, 0);
    if (e != last_err) drv_log("update err %d", e);
    last_err = e;
  }

public:
  EVRInitError Init(IVRDriverContext *ctx) override {
    VR_INIT_SERVER_DRIVER_CONTEXT(ctx);
    char forced[128] = {};
    EVRSettingsError se;
    VRSettings()->GetString("steamvr", "forcedDriver", forced, sizeof forced, &se);
    // Only next to ALVR: anywhere else (a vrlink session, a leftover registration) bind nothing.
    if (strcmp(forced, "alvr_server") != 0) {
      drv_log("inert, forcedDriver is '%s'", forced);
      return VRInitError_None;
    }
    // <dir>/bin/linux64/driver_mcp_eyegaze.so -> <dir>/gaze.sock
    Dl_info info;
    if (!dladdr((void *)&HmdDriverFactory, &info) || !info.dli_fname) {
      drv_log("inert, dladdr found no path");
      return VRInitError_None;
    }
    char path[4096];
    snprintf(path, sizeof path, "%s", info.dli_fname);
    for (int i = 0; i < 3; i++) {
      char *slash = strrchr(path, '/');
      if (!slash) {
        drv_log("inert, unexpected driver path '%s'", info.dli_fname);
        return VRInitError_None;
      }
      *slash = 0;
    }
    size_t dir_len = strlen(path);
    if (dir_len + strlen("/gaze.sock") >= sizeof addr.sun_path) {
      drv_log("inert, socket path under '%s' is longer than %zu bytes", path, sizeof addr.sun_path - 1);
      return VRInitError_None;
    }
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s/gaze.sock", path);
    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      drv_log("inert, socket failed: errno %d", errno);
      return VRInitError_None;
    }
    unlink(addr.sun_path); // a stale file from a crashed session
    if (bind(fd, (sockaddr *)&addr, sizeof addr) != 0) {
      drv_log("inert, bind %s failed: errno %d", addr.sun_path, errno);
      close(fd);
      fd = -1;
      return VRInitError_None;
    }
    drv_log("listening on %s", addr.sun_path);
    return VRInitError_None;
  }

  void Cleanup() override {
    close_socket();
    VR_CLEANUP_SERVER_DRIVER_CONTEXT();
  }

  const char *const *GetInterfaceVersions() override { return k_InterfaceVersions; }
  bool ShouldBlockStandbyMode() override { return false; }
  void EnterStandby() override {}
  void LeaveStandby() override {}

  void RunFrame() override {
    if (fd < 0) return;
    Packet p = {};
    FramePacket f = {};
    bool got = false, got_frame = false;
    unsigned char buf[64];
    for (;;) {
      ssize_t n = recv(fd, buf, sizeof buf, 0);
      if (n < 0) break; // EAGAIN, or an error that the next frame meets again
      uint32_t magic = 0;
      if (n >= (ssize_t)sizeof magic) memcpy(&magic, buf, sizeof magic);
      if (n == (ssize_t)sizeof p && magic == kMagic) {
        memcpy(&p, buf, sizeof p);
        got = true;
      } else if (n == (ssize_t)sizeof f && magic == kFrameMagic) {
        memcpy(&f, buf, sizeof f);
        got_frame = true;
      }
    }
    double now = now_s();
    if (got_frame) {
      if (!(frame_ready[kLeft] && frame_ready[kRight])) find_frame_controllers();
      send_frame_inputs(f.inputs);
      last_frame_packet = now;
    } else if (frame_sent && now - last_frame_packet > 1.0) {
      send_frame_inputs(0); // the stream stopped: let go
    }
    if (got && !gaze_off) {
      if (!attached) {
        PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(k_unTrackedDeviceIndex_Hmd);
        if (c == k_ulInvalidPropertyContainer) return; // no HMD yet; a later datagram retries
        ETrackedPropertyError pe = VRProperties()->SetBoolProperty(c, Prop_SupportsXrEyeGazeInteraction_Bool, true);
        EVRInputError ce = VRDriverInput()->CreateEyeTrackingComponent(c, "/eyetracking", &h);
        drv_log("attached, prop err %d, create err %d", pe, ce);
        if (ce != VRInputError_None) {
          gaze_off = true; // stay silent about gaze for good; the Steam Frame buttons still come in here
          return;
        }
        attached = true;
      }
      VREyeTrackingData_t d = {};
      d.bActive = true;
      d.bValid = d.bTracked = p.tracked != 0;
      d.vGazeOrigin = {{0, 0, 0}};
      d.vGazeTarget = {{p.dir[0], p.dir[1], p.dir[2]}}; // 1 m away
      d.flEyeOpenness[0] = d.flEyeOpenness[1] = 1;
      d.bEyeOpennessValid = false;
      update(d);
      active = true;
      last_packet = now;
    } else if (attached && active && now - last_packet > 1.0) {
      // the stream stopped: one inactive sample, as vrlink sends
      VREyeTrackingData_t d = {};
      d.vGazeTarget = {{0, 0, -1}};
      update(d);
      active = false;
    }
  }
};

static Provider g;

extern "C" __attribute__((visibility("default"))) void *HmdDriverFactory(const char *name, int *ret) {
  if (!strcmp(name, IServerTrackedDeviceProvider_Version)) return &g;
  if (ret) *ret = VRInitError_Init_InterfaceNotFound;
  return nullptr;
}
