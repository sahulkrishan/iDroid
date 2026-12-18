// SPDX-License-Identifier: GPL-3.0-or-later

// The host's end of the device's panel. The phone has a display and a touch sensor wired
// to the SoC; here both end at a socket, where host programs take the frames the framebuffer
// presents and send the touches the digitizer reports. The Android app's is a Unix socket
// in its private directory (--panel-socket), which only the app's own processes can reach:
// any program on the phone can connect to a TCP port on the loopback interface and so read
// the screen and touch it (#1521). A tool beside a shell's boot (tools/panel.py) uses TCP on
// 127.0.0.1 (--panel-port, 27042 by default; the app's boots pass 0, none).
//
// Server to client, 16-byte headers:
//   clock sample: u32 'IDTS', u64 host monotonic nanoseconds, u32 0, only on request;
//   keyboard LEDs: u32 'IDKL', u32 slot, u32 mask (bits 0 Num, 1 Caps, 2 Scroll), u32 0;
//   gamepad player LEDs: u32 'IDGL', u32 mask (players 1..4), u32 0, u32 slot;
//   gamepad RGB light: u32 'IDGC', u32 0xRRGGBB, u32 0, u32 slot;
//   gamepad motion: u32 'IDGE', u32 enabled (0/1), u32 0, u32 slot;
//   gamepad vibration: u32 'IDGV', u32 each motor's sustained amplitude (0..255), a byte
//     each from the low one: 0 left handle, 1 right handle, 2 left trigger, 3 right trigger
//     (GameController's XboxHapticCapabilityGraph), u32 a pulse that came since the last
//     'IDGV' (amplitude | motor << 8; 0: none), u32 slot. Sent when either changes;
//   a frame: u32 'IDFB', u32 width, u32 height, u32 sequence, then width * height * 4
//     bytes of RGBA (sent when the picture is not the one sent last);
//   the panel's power: u32 'IDPW', u32 on, u32 refresh rate, u32 slider + 1
//     (0: unavailable, otherwise 1..65537. Off: the screen is dark
//     whatever the last frame was; the rate, in Hz, is how often iOS draws at most, which
//     is what the client's screen should refresh at: 0 from a server that does not say);
//   a motion sensor's rate: u32 'IDSR', u32 sensor (1 accelerometer, 2 gyro, 3 magnetometer,
//     4 device motion, 5 orientation), u32 microseconds between the samples iOS wants of it,
//     0: none (sensor off), u32 0. Sent when it changes and, for the sensors that are on, to
//     a client that connects.
//   a hardware cursor image: u32 'IDCB', u32 width, u32 height, u32 sequence, then
//     width * height * 4 bytes of RGBA8888 (sent when the cursor pixels change);
//   a hardware cursor position: u32 'IDCP', u32 (x_i16 | y_i16 << 16),
//     u32 (w_u16 | h_u16 << 16), u32 ((visible ? 0x80000000 : 0) | panel_w | (panel_h << 16))
//     in framebuffer pixels (sent immediately without the CPU scanout frame rate cap).
// Client to server, 20 bytes each but 'IDDM', 'IDKB', 'IDMD', 'IDMR', 'IDGD', 'IDGT' and 'IDGP':
//   a touch change: u32 'IDTC', u32 finger, u32 phase (0 down, 1 move, 2 up, 3 cancel), f32 x,
//     f32 y (0..1 across the panel, origin top left);
//   a relative trackpad contact: 'IDTP', same fields as 'IDTC', normalized across the trackpad;
//   when the touch, keyboard, mouse, gamepad and sensor samples that follow happened: u32 'IDTM', u64
//     nanoseconds of the host's monotonic clock (CLOCK_MONOTONIC, which Android's input
//     events are stamped with), u64 0. A screen gives a frame's samples all at once:
//     without their times iOS sees them bunched, and a finger's speed is taken from the
//     times. 0, and a client that never says: each happened when it arrived;
//   request the clock used by IDTM (for clients on another clock): u32 'IDTS', then zeros;
//   a phone button: u32 'IDKY', u32 HID usage page, u32 usage, u32 down, u32 0;
//   a keyboard or mouse: u32 'IDKB' or 'IDMD', u32 slot (0..7 per kind), DeviceInfo (zero for detach);
//   a keyboard key: u32 'IDKK', u32 slot, u32 HID page, u32 usage, u32 down;
//   a controller: u32 'IDGD', u32 generation << 8 | slot (0..3), DeviceInfo (zero for detach);
//     IDGL, IDGC, IDGE and IDGV echo the entire slot word. Input samples use the slot alone.
//   a game controller's state, 32 bytes: u32 'IDGP', u32 buttons (bit 0 A, 1 B, 2 X, 3 Y,
//     4 left shoulder, 5 right shoulder, 8 left stick's button, 9 right stick's, 12 up,
//     13 down, 14 left, 15 right, 16 menu, 17 options, 18 home, 19 share, 20..23 M1..M4,
//     24..31 slot), f32 left stick x, y, right
//     stick x, y (-1..1, y positive up), f32 left trigger, right trigger (0..1). Sent when it
//     changes; all zero when the controller is gone;
//   controller motion: u32 'IDGS', u32 slot << 24 | sensor (1 accel, 2 gyro), f32 x, y, z
//     in g and radians per second. Never routed to the handset sensors;
//   controller touchpad, 24 bytes: u32 'IDGT', u32 slot << 24 | contacts (bits 0,1) | click
//     (bit 2), f32 first x, y, second x, y (-1..1, y positive up);
//   a mouse report, 32 bytes: u32 'IDMR', u32 slot, u32 buttons (left, right, middle, back,
//     forward, 6..8), f32 relative x, y (right/down), horizontal and vertical wheel (right/up), u32 reserved;
//   Apple Pencil stylus pose for the next stylus report: u32 'IDPA', f32 pressure (0..1),
//     f32 tilt_rad (0..pi/2 from vertical), f32 azimuth_rad (0..2*pi), u32 flags;
//   Apple Pencil stylus report: u32 'IDPN', u32 phase (0 hover_enter, 1 hover_move,
//     2 hover_exit, 3 down, 4 move, 5 up, 6 cancel), u32 flags (bit 0 in_range, bit 1 touch,
//     bit 2 eraser, bit 3 barrel), f32 x, f32 y (0..1 across the panel);
//   a pointer event: u32 'IDPT', u32 buttons (1 left, 2 right, 4 middle, 8 back, 16 forward),
//     u32 flags (bit 0: absolute 0..1 across panel, 0: relative panel pixels), f32 x, f32 y;
//   a wheel's turn: u32 'IDCR', f32 dy (positive scrolls up/down per device), f32 dx, then
//     zeros;
//   a motion sensor's sample: u32 'IDSN', u32 sensor (as 'IDSR'), f32 x, f32 y, f32 z, in
//     iOS's terms: the device's axes (x to the right, y to the top of the screen, z out of
//     it), and g (the phone lying face up reads z -1), radians a second (counterclockwise
//     about the axis seen from its end), microtesla. Orientation: x is which way up the phone
//     is held, as UIDeviceOrientation numbers it (1 portrait, 2 upside down, 3 landscape with
//     the top to the left, 4 to the right, 5 face up, 6 face down), sent when it changes;
//   a device motion sample, 48 bytes: u32 'IDDM', f32 attitude (a quaternion x, y, z, w, from
//     a reference frame with z vertical to the device's axes), f32 rotation rate x, y, z
//     (radians a second, without the gyro's bias), f32 user acceleration x, y, z (g, without
//     gravity, as the accelerometer's), u32 0;
//   which pictures it takes: u32 'IDNP', u32 1, then zeros: none that the GPU's host shows
//     itself (the display link, kernel/display_link.h), which the app that shows those has
//     no use for. With u32 0, every picture again;
//   hardware cursor layer opt-in: u32 'IDCU', u32 enable (1: send 'IDCB'/'IDCP' cursor
//     packets to this client, 0: omit them), then zeros. Clients that never send 'IDCU'
//     do not receive cursor packets.
// All little-endian. The process whose framebuffer or digitizer client comes first
// (backboardd) serves the socket.
//
// The speaker ends at a second socket: --audio-socket, and on TCP the port after the
// panel's. The audio driver in the guest (guest/audio) writes what the audio server mixes
// for the built-in speaker to /dev/idroid-audio: 16 bytes that say what the samples are
// (u32 'IDAU', u32 sample rate, u32 channels, u32 bits per sample), then interleaved PCM,
// one write per IO cycle while there is sound. The process that opens the device
// (audiomxd) serves the socket: a client gets the 16 bytes, then the samples as they are
// played. One that does not keep up loses whole cycles, never part of one.
//
// The battery's fuel gauge uses a Unix socket in the Android app's private directory.
// The host's battery (Android's BatteryManager) is the phone's. The client writes one 40-byte
// record whenever it changes: u32 'IDBT', then i32 each: percent, BatteryManager status,
// plugged (BatteryManager.BATTERY_PLUGGED_* bits), present, temperature (0.1 degrees
// Celsius), millivolts, milliamps (into the battery: negative while it discharges), the
// charge left in mAh and the charge cycles (-1 each: not known). The first process (launchd)
// serves it from the start: a process reads whether there is a battery once (MobileGestalt's
// gas-gauge-battery, from BatteryInstalled), so the first reading must come before them.
// The same link carries 48-byte location fixes (kernel/sensors.h) when they update:
//   u32 'IDLC', f64 latitude, f64 longitude (degrees, WGS 84), f32 altitude (m, NaN: not
//   known), f32 horizontal accuracy (m), f32 vertical accuracy, f32 speed (m/s),
//   f32 course (degrees; each of the last three < 0: not known), i64 when Android made
//   the fix (ns of CLOCK_BOOTTIME, Location.getElapsedRealtimeNanos).
// An ikernel that does not know a record's magic ends the connection; the app connects again.
//
// The camera LED torch uses a second Unix socket in the Android app's private directory
// (--torch-socket, served from the first process). Client (Android's TorchLink) to server,
// 16-byte status records: u32 'IDTS', u32 flags (bit 0 available, bit 1 on, bit 2 has flash,
// bit 3 capability reported, bit 4 bridge enabled),
// u32 max strength (API 33+ FLASH_INFO_STRENGTH_MAXIMUM_LEVEL, 1 if on/off only, 0 if no
// flash), f32 level (0..1). Server to client, 12-byte request records: u32 'IDTR', u32 op
// (0: explicit off, 1: on, 2: release if still owned by iDroid), f32 level (0..1). All
// little-endian; peer UID checked with SO_PEERCRED. Guest processes open /dev/idroid-torch
// (kernel/torch.h) to read status and write requests (op 0 or 1).
#pragma once
#include <cstddef>
#include <cstdint>

namespace idroid::hostlink {

inline constexpr int kDefaultPort = 27042;
extern int g_port;        // --panel-port; 0: no socket
extern const char* g_panel_socket;  // --panel-socket: the panel's Unix socket, or nullptr
extern const char* g_audio_socket;  // --audio-socket: the speaker's Unix socket, or nullptr
extern int g_refresh_hz;  // --refresh: the panel's refresh rate

// The motion sensors, by their number in 'IDSR' and 'IDSN'.
enum Sensor : int { kAccelerometer = 1, kGyro = 2, kMagnetometer = 3, kDeviceMotion = 4, kOrientation = 5 };
inline constexpr int kSensors = 5;

inline constexpr unsigned kKeyboards = 8;
inline constexpr unsigned kMice = 8;
inline constexpr unsigned kGamepads = 4;
struct DeviceInfo {
  // Flags: present, Globe, Bluetooth, USB; bits 8..15: usages E0..E7; 16 Caps, 17 Fn.
  // Controllers: 1 accel, 4 RGB, 5 paddles, 6 paired Joy-Con, 7 gyro, 8 touchpad;
  // bit 9: motor count known; bits 10..12: Android motor channels (0, 1, 2 or 4);
  // bits 16..23 instead hold battery percent + 1 (0 if unknown).
  // For mice bits 8..11 give button count (0: legacy template); bits 5/6
  // indicate vertical/horizontal wheel axes when a count is supplied.
  uint32_t vendor, product, flags;
  char uuid[40], name[128];  // NUL-terminated UTF-8
};
static_assert(sizeof(DeviceInfo) == 180);
extern DeviceInfo boot_keyboards[kKeyboards];
extern DeviceInfo boot_mice[kMice];
extern DeviceInfo boot_gamepads[kGamepads];
void keyboard_leds(unsigned slot, int source, uint32_t mask);

struct Input {
  enum Kind : uint32_t { kTouch, kTrackpad, kKey, kStylus, kDisconnected, kWheel, kSensor, kDeviceMotion, kGamepad, kMouse,
                         kMouseDevice, kKeyboard, kKeyboardKey, kGamepadDevice, kPadSensor, kPadTouch, kPointer } kind;
  unsigned slot;
  const DeviceInfo* device;  // device inventory, valid for the synchronous sink call
  int source;  // panel connection that owns the contact until lift or disconnect
  uint32_t a, b;  // touch: finger, phase; key: usage page << 16 | usage, down; sensor: Sensor; gamepad: buttons; pointer: buttons, flags
  float x, y, z;  // touch: x, y; wheel: x, y; pointer: dx, dy; sensor: x, y, z
  float pressure;  // stylus tip pressure (0..1)
  float altitude;  // stylus tilt from vertical in radians (0..pi/2, 0 = perpendicular)
  float azimuth;   // stylus azimuth angle in radians (0..2*pi, 0 = +X right, pi/2 = +Y down)
  float motion[10];  // device motion, gamepad or mouse axes in wire order
  uint64_t time_ns;  // host monotonic clock (0: now)
};
using InputSink = void (*)(const Input&);

// Starts serving (once per process). Input goes to the sink, on the link's thread.
void start();
void set_input_sink(InputSink sink);

// Serves the battery link from the first process, which lives as long as the system: the
// gauge has its first reading before the processes that read it start. Readings go to
// kernel/battery.h.
bool serve_battery(const char* path);
void battery_before_fork();
void battery_after_fork(bool child);

// Serves the torch link from the first process. Status goes to and requests come from
// kernel/torch.h.
bool serve_torch(const char* path);
void torch_before_fork();
void torch_after_fork(bool child);

// Serves the Wi-Fi link from the first process. Live Wi-Fi state goes to kernel/wifi.h.
bool serve_wifi(const char* path);
void serve_wifi_client(int fd);
void wifi_before_fork();
void wifi_after_fork(bool child);

// Internal poll-loop state for the torch link (exposed for host unit testing).
struct TorchSession {
  int ls = -1;
  int wake = -1;
  uint32_t uid = 0;
  int32_t self_host_pid = 0;
  int client = -1;
  int owner_pidfd = -1;
  int32_t watched_pid = 0;
  bool allow_pidfd = true;  // cleared once the host reports ENOSYS
  uint8_t rec[16] = {};
  size_t have = 0;
  uint32_t sent_cmd_gen = 0;

  void clear_owner_watch();
  bool sync_owner_watch(uint32_t op, int32_t owner_pid);
  void drop_client();
  void send_desired();
  bool handle_poll(short ls_revents, short wake_revents, short client_revents, short owner_revents,
                   int polled_client, int polled_owner_pidfd, int32_t polled_owner_pid);
  void shutdown();
};

// The panel is switched on or off (it starts on).
void power(bool on);
// CoreBrightness's 16.16 slider (DisplayBrightnessSliderPosition). Guest IOKit runs in
// forked children; the value is published in shm. The panel listener (often also a guest)
// copies it into process-local state for IDPW.
void init_brightness();
void brightness(uint32_t slider);

// How often iOS wants a motion sensor's samples (microseconds between them, 0: none).
void sensor_interval(Sensor sensor, uint32_t us);
void gamepad_owner(unsigned slot, int source, uint32_t generation = 0);
void gamepad_color(unsigned slot, uint32_t rgb);
void gamepad_motion(unsigned slot, bool enabled);
// A whole Xbox LEDMode or a single MFi player indicator, in one update.
void player_light(unsigned slot, uint32_t mask, uint32_t value);
// A command for the game controller's motors (guest/gamepad): amplitude (0..255) | motor << 8
// (as 'IDGV' numbers them; 255: all stop) | 0x10000 for a pulse rather than a level.
void gamepad_motor(unsigned slot, uint32_t report);

// The picture: what the framebuffer shows now, BGRA8 or RGBA16F rows. The link
// reads it between lock and unlock (lock: false if there is none), when it is told the
// picture changed and has a client to send it to: at most kMaxFps times a second, and
// not at all if what it reads is what it sent last.
struct Picture {
  const uint8_t* pixels;
  uint32_t width, height;
  uint64_t bytes_per_row;
  bool rgba16f;
};
inline constexpr int kMaxFps = 60;
// Nominal-deadline scanout pacer: advances `next_scan_us` by the full refresh period while
// allowing bounded early delivery (period / 10) for VSync jitter. Steady refresh-rate swaps
// do not phase-beat against the throttle, idle gaps reset the deadline without accumulating
// burst credit, and sustained faster-than-refresh input stays capped at `cap_fps`.
struct ScanPacer {
  uint64_t next_scan_us = 0;

  uint64_t wait_us(uint64_t now_us, int cap_fps) {
    if (!next_scan_us || cap_fps <= 0) return 0;
    const uint64_t period = 1000000ULL / static_cast<uint64_t>(cap_fps);
    const uint64_t early = period / 10;
    const uint64_t max_deadline = now_us + period + early;
    if (next_scan_us > max_deadline) next_scan_us = now_us + period;
    const uint64_t earliest = next_scan_us > early ? next_scan_us - early : 0;
    return now_us < earliest ? earliest - now_us : 0;
  }

  void note_scan(uint64_t now_us, int cap_fps) {
    if (cap_fps <= 0) return;
    const uint64_t period = 1000000ULL / static_cast<uint64_t>(cap_fps);
    const uint64_t early = period / 10;
    if (!next_scan_us || now_us > next_scan_us + early || next_scan_us > now_us + period + early)
      next_scan_us = now_us + period;
    else
      next_scan_us += period;
  }
};
void set_scanout(bool (*lock)(Picture*), void (*unlock)());
// The picture changed. `shown_by_host`: the GPU's host shows this one itself, so only a client
// that takes those too reads it.
void changed(bool shown_by_host = false);
void cursor_image(uint32_t width, uint32_t height, const uint8_t* rgba);
void cursor_pos(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t panel_w, uint32_t panel_h,
                bool visible);

// Opens the speaker (kAudioDevice in devfs): the descriptor the guest writes to, with
// O_CLOEXEC if asked. Writes never wait. -1 with errno on failure.
inline constexpr char kAudioDevice[] = "/dev/idroid-audio";
int audio_open(bool cloexec);

// The speaker's volume, from the driver in the guest to the app that plays its sound:
// /dev/idroid-volume, 8-byte records, u32 'IDVL' and f32 (0..1), one when iOS's volume
// changes. The app reads them from a socket beside the root (g_volume_socket).
inline constexpr char kVolumeDevice[] = "/dev/idroid-volume";
inline constexpr uint32_t kVolumeMagic = 0x4C564449;  // 'IDVL'
// The same record, marked: the level kept while the app was away, sent to a link that comes
// back. The app answers whose volume is newer before it reads one, and a marked record is
// that answer's replay, to drop when the phone's was changed outside. A level of iOS's own
// is never marked.
inline constexpr uint32_t kVolumeReplayMagic = 0x52564449;  // 'IDVR'
extern const char* g_volume_socket;
int volume_open(bool cloexec);
void volume_before_fork();
void volume_after_fork(bool child);

}  // namespace idroid::hostlink
