// OpenVR driver that gives ALVR's HMD (device 0) an /eyetracking component fed by SteamVR-MCP.
// vrclient advertises XR_EXT_eye_gaze_interaction only from device 0, and stock ALVR 21 creates no
// /eyetracking, so this driver attaches one to ALVR's container and reads gaze datagrams from
// <driver dir>/gaze.sock. The wire format must equal src/eye_gaze.rs.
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
  bool active = false; // the last update sent was an active sample
  VRInputComponentHandle_t h = k_ulInvalidInputComponentHandle;
  double last_packet = 0;
  int last_err = VRInputError_None;

  void close_socket() {
    if (fd < 0) return;
    close(fd);
    unlink(addr.sun_path);
    fd = -1;
  }

  void update(const VREyeTrackingData_t &d) {
    EVRInputError e = VRDriverInput()->UpdateEyeTrackingComponent(h, &d, 0);
    if (e != last_err) drv_log("mcp_eyegaze: update err %d", e);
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
      drv_log("mcp_eyegaze: inert, forcedDriver is '%s'", forced);
      return VRInitError_None;
    }
    // <dir>/bin/linux64/driver_mcp_eyegaze.so -> <dir>/gaze.sock
    Dl_info info;
    if (!dladdr((void *)&HmdDriverFactory, &info) || !info.dli_fname) {
      drv_log("mcp_eyegaze: inert, dladdr found no path");
      return VRInitError_None;
    }
    char path[4096];
    snprintf(path, sizeof path, "%s", info.dli_fname);
    for (int i = 0; i < 3; i++) {
      char *slash = strrchr(path, '/');
      if (!slash) {
        drv_log("mcp_eyegaze: inert, unexpected driver path '%s'", info.dli_fname);
        return VRInitError_None;
      }
      *slash = 0;
    }
    size_t dir_len = strlen(path);
    if (dir_len + strlen("/gaze.sock") >= sizeof addr.sun_path) {
      drv_log("mcp_eyegaze: inert, socket path under '%s' is longer than %zu bytes", path, sizeof addr.sun_path - 1);
      return VRInitError_None;
    }
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s/gaze.sock", path);
    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      drv_log("mcp_eyegaze: inert, socket failed: errno %d", errno);
      return VRInitError_None;
    }
    unlink(addr.sun_path); // a stale file from a crashed session
    if (bind(fd, (sockaddr *)&addr, sizeof addr) != 0) {
      drv_log("mcp_eyegaze: inert, bind %s failed: errno %d", addr.sun_path, errno);
      close(fd);
      fd = -1;
      return VRInitError_None;
    }
    drv_log("mcp_eyegaze: listening on %s", addr.sun_path);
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
    bool got = false;
    unsigned char buf[64];
    for (;;) {
      ssize_t n = recv(fd, buf, sizeof buf, 0);
      if (n < 0) break; // EAGAIN, or an error that the next frame meets again
      if (n != (ssize_t)sizeof p) continue;
      uint32_t magic;
      memcpy(&magic, buf, sizeof magic);
      if (magic != kMagic) continue;
      memcpy(&p, buf, sizeof p);
      got = true;
    }
    double now = now_s();
    if (got) {
      if (!attached) {
        PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(k_unTrackedDeviceIndex_Hmd);
        if (c == k_ulInvalidPropertyContainer) return; // no HMD yet; a later datagram retries
        ETrackedPropertyError pe = VRProperties()->SetBoolProperty(c, Prop_SupportsXrEyeGazeInteraction_Bool, true);
        EVRInputError ce = VRDriverInput()->CreateEyeTrackingComponent(c, "/eyetracking", &h);
        drv_log("mcp_eyegaze: attached, prop err %d, create err %d", pe, ce);
        if (ce != VRInputError_None) {
          close_socket(); // another driver owns /eyetracking, so stay silent for good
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
