# Architecture & Layout

Technical overview of how iDroid runs unmodified iOS user space on Android, how the Android
app and links are structured, and where everything lives in the repository.

## Core design

- **`ikernel` plays XNU.** `ikernel` (`kernel/`, static C++20 arm64 binary) maps the
  firmware's dyld shared cache, `dyld`, and the target Mach-O executable, then enters guest
  code. Every `svc #0x80` the guest executes is trapped by a `seccomp` filter keyed on the
  instruction's address and answered by `ikernel`: BSD system calls, Mach traps, Mach IPC
  (ports, rights, messages, port sets, MIG requests to kernel objects), `kqueue`/`kevent`,
  the pthread workqueue, and IOKit.
- **Each iOS process is a Linux process**, created by `fork`. The kernel state shared across
  processes (ports, messages, the process table, IOSurfaces, memory entries) lives in a
  single shared memory arena.
- **Mach fileports** keep the original open file description, including its access
  mode and offset. Regular files stay queued as `SCM_RIGHTS` until the last send
  right goes away. Each `fileport_makefd` peeks a new descriptor. Discarding the
  message leaves the guest's POSIX record locks intact. The first eight queues
  are inherited across forks. Additional queues and other descriptors such as
  sockets use `pidfd_getfd` where available, or a Unix socket relay on older hosts.
  When another task drops the last right, the owner's IPC watcher releases its
  private descriptor even if the owner never uses a kqueue.
- **One-time shared cache preparation (`fwprep cache`).** Ahead of boots, the dyld shared
  cache is rebased at slide 0 with thread-pointer reads rewritten. `arm64e` code runs with
  pointer-authentication keys switched off, so signed pointers behave as plain pointers.
  CPUs with PAuth need Linux 5.13+ or a kernel with PAC key control backported, such as
  Android 5.10 GKI. The minimum without PAuth is Linux 4.19. Where a processor lacks
  Armv8.3 features (RCpc, JSCVT, PAuth), authenticated branches and loads
  are rewritten to plain forms (and `LDAPR` to `LDAR` when RCpc is absent); remaining
  unsupported instructions trap and are handled in software by `ikernel` (`isa_compat.cpp`,
  experimental). A shared-cache `pacga` that traps is rewritten to a branch into a stub
  that computes the same keyed code without a signal ([pacga.md](pacga.md)).
- **Hardware is described, not emulated.** The IOKit registry is generated from the phone's
  own device tree (`fwprep registry`). Without GPU acceleration, the display is a
  framebuffer service that Core Animation's software renderer draws into; touch, buttons,
  the ring/silent switch, the phone's accelerometer, gyroscope and magnetometer, and the
  device motion and device orientation its motion coprocessor would report are HID event
  services. With GPU acceleration, Metal runs over Vulkan on the phone's GPU
  ([gpu/README.md](../gpu/README.md)). Speaker output is handled by iDroid's own driver
  inside iOS (`guest/audio`), loaded by iOS's audio server as a third-party plugin.
- **The Android app is the phone.** The app packages `ikernel` (and `fwprep` / `gpu-host`
  where built) as native libraries under `lib/arm64/`, stores the firmware in its private
  data directory, boots `launchd` when opened, presents the screen, and plays audio. Every
  iOS process is a child of the app's process, with its UID, inside its sandbox.

## Firmware preparation (`tools/fwprep`)

`tools/fwprep` (Go, with cgo for LZFSE and zlib) is the single implementation of every firmware
preparation step, compiled both as `libfwprep.so` for the Android app and as a host binary
(`build/host/fwprep`) for computer-side scripts:

1. **Firmware download / import (`SetupActivity`, `FirmwareDownload.java`).** The app
   downloads the three IPSW members it needs (the device tree, the System volume, and the OS
   cryptex — ~11 GB) from Apple's CDN via HTTP byte ranges, resumable and verified against
   the ZIP's CRCs, into `files/firmware/` (or reads them directly from a local IPSW on the
   phone).
2. **Unpacking (`fwprep install`).** Reads the APFS images directly out of the AEA archives
   (using the key from the URL Apple embeds in them) and unpacks the System volume and OS
   cryptex into the root directory. The AEA reader passes authenticated plaintext buffers
   directly to its cache. It recycles an evicted buffer only after the last reader has
   finished copying from it. The APFS reader keeps parsed nodes with their validated
   blocks and inflates complete zlib chunks directly into the worker's output buffer.
   One walker creates parent directories. Workers create
   empty directories and unpack files, writing each inode once before linking or copying
   its other names. The install skips the dyld symbols, atlas and maps that cache
   preparation would delete. The standalone `fwprep extract` keeps them.
3. **Shared cache (`fwprep cache`).** During installation, each worker rebases a subcache
   at slide 0 and rewrites thread-pointer accesses and ISA compatibility instructions
   (`-ldar`, `-nopauth`, `-nolse2`) as soon as it finishes writing that file. This avoids reading
   several GB back from storage. The cache step then uses the main file's UUID to select
   and apply the patches defined in `tools/fwprep/cache.go`. The standalone `fwprep cache`
   still does all of this on an extracted directory.
4. **IOKit registry (`fwprep registry`).** Compiles the device tree into
   `System/Library/Caches/idroid/registry.bin`. The app refreshes older registries at boot.
   For local IPSW installs without a retained tree, fwprep updates the battery and motion
   sensor services in the existing registry and leaves the Data volume in place.
5. **Data volume (`fwprep data`).** Creates what a restore leaves on an iPhone: Data volume
   directories, persona manifest, finished Setup Assistant state, missing-hardware daemons
   disabled, lock screen switched off (`SBDontLockEver` as a managed preference; keep it
   with `-lockscreen` / `IDROID_LOCKSCREEN=1`), and the sparse APFS disk image formatted by
   the firmware's own `newfs_apfs` (what `/dev/disk0s1` reads as for boot-time `fsck`; the
   files themselves live in the root directory).
6. **Launchd jobs (`fwprep job`).** Registers iDroid's own guest daemons into the firmware's
   `launchd` job cache (`/System/Library/xpc/launchd.plist`).

`fwprep install` reports each completed step's elapsed time on stderr. These timings appear
in the CI install log and in the app's `fwprep.log`. Download and first boot are separate.

### A second device: Apple Watch (experimental)

`fwprep install -device Watch7,1` makes a root out of watchOS 27.2 (24S118) for an Apple
Watch Series 9 the same way. What differs is the firmware's, and fwprep and ikernel take it
from the firmware, not from a switch:

- **No OS cryptex.** The shared cache is on the System volume; `ikernel` looks for it in
  the cryptex first and then there. The code patches are chosen by the cache's UUID.
- **Identity.** `fwprep registry` writes `System/Library/Caches/idroid/identity` (model,
  board, system version, panel) beside the registry for a root that is not the phone's;
  `ikernel` answers `sysctl` and sizes the framebuffer from it, and is the phone without it.
  The panel's shape reaches the app too: the GPU's host draws the guest's panel size
  (`Gpu.java` passes the identity's `panel_width`/`panel_height` as `--mode`), and
  `PanelView` lays the panel out by the size the display link's pictures carry
  (`DisplayLink.frameSize`), which is that mode's: under hardware rendering the pictures go
  to the layer, not through the link's frames, so the view's bitmap never sees them. A
  watch's case keeps its own geometry (`WatchCase`), so its layout ignores the host's size.
- **No personas.** A watch's `launchd` spawns nothing into a persona; a process without one
  is in the system persona there.
- **Carousel, not SpringBoard**, is kept in the job cache; setup (pairing with a phone) is
  skipped with the firmware's own `ForceNoBuddy`.

The watch's faces need Metal (without a device NanoTimeKit shows a fallback face): the watch
draws through the GPU's host as the phone does, where the host takes the phone's GPU, with the
Metal bundle linked once more for watchOS (`scripts/build-gpu.sh`, `gpu/bundle/compat/watch`);
on the CPU elsewhere. It is told it runs on its battery (a watch that charges shows Nightstand
mode when left alone) unless Settings says it is on its charger.

In the app, `Device` names the devices; the watch's root, firmware and logs are under
`files/watch/`, the phone's where they always were, and the settings switch between them
(one runs at a time). The watch's panel is drawn a whole number of times its
own pixels inside a case (`WatchCase`), whose Digital Crown turns under a finger: the panel
link's `IDCR` message, which ikernel hands on as a scroll event.

### A third device: iPad (experimental)

`fwprep install -device iPad14,1` makes a root out of iPadOS 27.2.1 (24B156) for an iPad mini
(6th generation, Wi-Fi). It is the phone's chip and the phone's build, so nearly all of it is
the phone's path: an OS cryptex, personas, SpringBoard, the phone's daemons and guest files,
and the phone's code patches (chosen by the cache's UUID; the functions are the same ones).
`identity::ios()` is what `ikernel` asks where a phone and an iPad agree. What differs:

- **Identity and registry.** The identity file names the iPad and its 1488×2266 panel at
  326 ppi; `chosen` has the phone's fuse state and `display-scale` 2.
- **A backlight driver.** The iPad's panel is an LCD. BrightnessControl and CoreBrightness
  (in `backboardd`) build the display's brightness modules, and with them libEDR's server,
  only for a service matching `backlight-control`; without it Core Animation waits on that
  server at every change of the display's state and SpringBoard's backlight watchdog ends
  SpringBoard every 100 seconds. `fwprep registry` adds an `AppleARMBacklight` under the
  tree's `backlight` node where the node has an LCD's current table, with the brightness
  range and calibration from the tree's own product values. The phone publishes the same
  virtual control on its OLED panel so CoreBrightness can track the slider. The last word
  of IDPW carries its 16.16 position plus one (zero means unavailable). Guest IOKit
  `set_properties` runs in forked children, so the published value lives in shm; the
  process that serves the panel link copies it for IDPW. An opt-in setting applies it to
  the iDroid window only, leaving Android system brightness alone.

From the shell, boot an iPad's root with `ikernel` itself, as the app does:

```sh
adb shell "cd /data/local/tmp/idroid && ./ikernel --root root --guest-env CA_DISABLE_ASYNCHRONOUS=1 /sbin/launchd"
```

`scripts/boot.sh` is the phone's and is not for an iPad's root: it puts the phone's device
tree and the registry made from it into the root, which takes the iPad's own (and its
backlight driver) away.

In the app it is a third `Device` (`files/pad/`), drawn as the phone is, without a case.
Its panel is larger than a phone's screen shows well, so two fingers on it make the picture
larger and move it (`PanelView`: the view's rectangle grows, iPadOS's panel keeps its size and
a touch lands where the finger is on the picture); the button in the corner gives the two
fingers back to iPadOS for its own pinches.

## Hardware rendering

On devices with a supported Vulkan driver, Metal commands go through
[reims-vgpu](https://github.com/steelbrain/reims-vgpu) and `metal2vulkan` to Vulkan,
presenting each swap's surface via `AHardwareBuffer` straight to the app's layer with no
copy, at the screen's refresh rate. When the APK is built after `scripts/gpu-sources.sh` and
`scripts/build-gpu.sh`, the app carries `libgpuhost.so`, `libreims_vgpu.so`,
`libreims_vgpu_compile.so`, and `reims-graphics.bundle` and starts `gpu-host` automatically
(`Gpu.java`). Where the host does not start, the app boots iOS on the CPU only if the user
chose CPU rendering in the setup guide (`Gpu.cpuAllowed`).

See [gpu/README.md](../gpu/README.md) for the GPU architecture, build/test instructions, and
benchmarking, and [docs/gpu/README.md](gpu/README.md) for driver workaround deep dives.

## The Android app (`app/`)

`app/` (package `dev.idroid.panel`, plain Java + JNI, built without Gradle via
`scripts/build-apk.sh`):

- **Display & input (`PanelView.java`, `DisplayLink.java`, `PanelLink.java`, `OrientationLockSync.java`).** Shows the
  panel full-screen under Android's hidden system bars and around camera cutouts (sized as
  large as fits when aspect ratios differ). There are no on-screen hardware buttons:
  Android's volume keys map to iOS's volume keys, Android's ringer mode is the position of
  iOS's ring/silent switch (silent or vibrate is silent), Android's auto-rotate lock and
  iOS's Control Center orientation lock stay synchronized through `idroid-installd`
  (`/dev/idroid-orientation-lock` and `AXSpringBoardServer`, updating only the app window's
  orientation without `WRITE_SETTINGS`; iPadOS locks the way SpringBoard faces, so a
  tablet's lock is lifted first and set once SpringBoard faces the panel's way, after iOS
  confirmed the lift and, when it is not upright, the panel has re-sent its orientation (again
  if it went while the lock held), and iPadOS's own lock is put back
  so after a respring and for an app process that finds iOS running), and with no lock screen the side
  button does not lock (tapping wakes the panel if iOS turns it off). Edge swipes forward
  directly to iOS (Home, Control Center); Android briefly overlays system bars when a swipe
  starts at an edge.
  Android's back is iOS's where iOS has a use for it: a back gesture from the left edge is
  iOS's own back swipe (followed as the finger moves from Android 14, which tells the app of
  the gesture; before that only the middle of the edge, kept from Android, is iOS's), and one
  from the right edge, or the back button, is iOS's Home: Android gives a back to the app on
  every phone, which it does not do with a swipe up from the bottom. Before Android 14 the
  edge is the one the panel saw the touch come down at before Android took it. The whole
  right edge is Android's for this, so an iOS app's own swipe from that edge (Safari's
  forward) does not reach it.
  macOS uses native touchscreen input by default, including app-supported multi-finger
  gestures. Choose a mode under **Settings → Navigation and input → macOS touch input**
  or hold the pointer button on the key bar. **Touch as mouse** positions the cursor
  at the finger. Tap to click, drag with one finger, tap with two to right-click, or
  slide both to scroll. This mode works with apps that wait for mouse events, such
  as the zoom button's window menu on 26B131. A short press on the pointer button
  switches between **Trackpad** and the last direct mode without rebooting.
  When macOS is shown on an external display, the device running the app acts as a trackpad
  regardless of this setting.
- **Mac menus (`MacMenuBar.java`).** In either direct mode tap a menu title, then tap
  an item. In full screen, tap the top edge once to reveal the menu bar first. The Aqua
  agent checks the on-screen menu bar bounds on demand. Only a short tap on a visible
  bar sends a pointer click. A hidden edge receives a hover, and drags, multi-touch
  and touches without an agent reply follow the selected input mode.
- **Mac text input (`MacControls.java`, `guest/panel/mac-input.c`).** After login, tap **文**
  on the Mac key bar to compose text with Android's keyboard. The Aqua agent selects the
  built-in Unicode Hex Input layout while the panel holds a local socket open. The panel
  sends committed text over the normal HID link with one Option chord per printable
  character in the Basic Multilingual Plane. Tabs and line breaks use the actual
  Tab and Return keys. Terminal can lose supplementary characters such as many
  emoji. If a commit includes one, the panel rejects the entire commit before
  sending any keys and suggests using **Clipboard** instead.
  The clipboard is left alone. Up to 256 characters can be queued at a time.
  With a modifier down the panel only accepts one mapped ASCII key as a shortcut.
  Release modifiers before committing composed text.
  Closing the keyboard restores the previous layout. A manual layout change or loss of
  focus cancels pending text. The regular keyboard remains available without the agent.
- **Mac shortcuts.** Tap **⌘** to show editing actions such as Select All, Copy, Undo
  and Save. **Full Screen** sends **⌃⌘F** to enter or leave full screen in supported apps.
  These use the foreground Mac app's keyboard shortcuts and its own clipboard.
  **⇧**, **⌃**, **⌥** and **⌘** stay down for one key. For example, tap **⇧** then
  **←** to select the previous character. Tap a modifier again to cancel it.
- **Mac clipboard.** Tap **Clipboard** on the Mac key bar and choose the direction to
  copy plain text once (up to 65,534 UTF-8 bytes). Paste in the destination app as usual.
  Each action uses a separate connection to the Aqua agent. Nothing watches the
  clipboard in the background.
- **External HID queues.** Keyboards, mice and controllers buffer input during discovery
  and while the event reader is behind. A delayed reader can receive a final release
  without another physical input. Under sustained overload, intermediate events can be
  combined to preserve final key and controller states and net mouse travel.
  Each service has one event queue owner. Matching iterators retain the generation
  of each device so a delayed termination still identifies the departing device.
  Detaching discards undelivered input and releases controls already sent to the reader.
- **External keyboards.** Only connected keyboards publish HID services. The panel sends
  all eight slots on connection, including empty slots for devices unplugged during boot.
  On removal, held keys are released on the old queue before the service terminates.
  Keyboard Power events let iOS switch between physical and software input.
- **External mice.** A mouse source on a composite Android device is independent of its
  keyboard or controller. A typing keyboard's mouse interface activates on its first
  non-empty pointer report; movement, clicks and wheel events are buffered while the
  service opens. The phone reserves eight HID service slots. At boot and on each
  panel connection the host supplies its inventory; `backboardd` receives IOKit matching and
  termination notifications as devices come and go. Mouse reports carry timestamped relative
  motion, an eight-button mask and both scroll axes. The registry advertises the five
  standard Android button positions, extra positions as observed, and wheel axes
  reported by the device. The panel never turns mouse input
  into touches; iOS handles the pointer and clicks.
- **Controllers.** Up to four independent HID services appear and disappear as controllers
  connect and disconnect. Each has its own event queue. Sticks, triggers and game buttons
  arrive as extended gamepad events; system buttons are consumer keys on that service.
  Controller motion arrives as a vendor collection with accelerometer or gyro children,
  separate from the phone sensors. On pads with a touch surface or paddles the extended
  report also carries a full GameController element vector, so moving a finger preserves
  held buttons. The panel owning the slot receives player lights, RGB, motion control
  and motor commands. Switch player assignments stay virtual because even closing
  a light session can stall Android input globally. The panel sends bounded motor
  effects and renews held levels. On focus regain the panel restores the latest
  sustained levels for that connection and discards transient pulses.
  Android battery readings, when available, appear as `BatteryLevel`
  percentages in the registry. Paired Joy-Cons share a slot and use the lower known
  battery reading; each half keeps its own inputs and vibration channels.
  Stick and trigger travel use the joystick collection's axis ranges and dead zones.
  On combined devices, ambiguous keyboard arrows and Record stay with the typing keyboard.
- **Motion sensors (`MotionSensors.java`).** Android's accelerometer, gyroscope and
  magnetometer, each turned on while iOS wants it (CMMotionManager's updates, through the
  sensors' HID services in `backboardd`) at the rate it asks for; samples go over the panel
  link in iOS's units and with their times. What the iPhone's motion coprocessor would work
  out comes from Android's sensor fusion: device motion (attitude from the game rotation
  vector, rotation rate, user acceleration), which `locationd` reads through IOHIDLib's
  FastPath from a latest sample shared between processes, and which way up the phone is
  held (from gravity, sent when it changes), from which `locationd` tells `backboardd` how
  to turn the screen. `locationd` is enabled again for this (on a phone only: a watch's
  registry has no motion services).
- **Mac files (`IosFiles.java`).** Android's Files app and system file picker list **Mac Downloads**
  for an installed Mac. Open or save files there to work with the same files as Finder's
  **Downloads** folder, even when the Mac is off. Refresh or reopen a folder after changes
  on the other side. Nothing is copied automatically to Android's public Downloads folder.
- **Location (`LocationLink.java`).** While iDroid is in front on an iPhone or iPad, Android's
  fused (or GPS and network) provider's fixes go over the battery link, each with the time
  Android made it. `ikernel` keeps the latest in the shared arena and serves it as
  `net.idroid.location` only to a program signed with `dev.idroid.location.read`:
  `idroid-location` (`guest/location`), which hands it to `locationd` as its simulated
  location (CoreLocation's `CLSimulationManager`) and switches Location Services on once per
  root. While a GPS accessory is connected, `idroid-location` stops its simulation so
  `locationd` can use the receiver. It resumes from the latest Android fix two seconds after
  the last receiver disconnects, allowing a short reconnect. Apps still ask `locationd`,
  which answers as the user allowed each of them.
- **Audio (`AudioLink.java`).** Plays speaker audio from the audio link through an Android
  `AudioTrack` while the app is on screen. iOS controls its own volume with the volume keys,
  and Android's media volume scales on top.
- **Haptics (`HapticLink.java`).** iOS synthesizes its haptics as a waveform and plays it on an
  audio device with the UID `Actuator`, which the speaker's driver has too (`guest/audio`). The
  driver opens `/dev/idroid-haptic` while iOS runs that device, and `ikernel` connects it to
  the app's `haptic.sock`. `HapticDetector` finds the taps and the vibrations in the
  waveform, and `Haptics` plays them on the device's motor. Taps can use OPPO's linear motor
  effects or RichTap on devices without Android click and tick primitives. Sustained vibrations
  use Android's vibrator. iOS's haptic server starts once
  `AHSFirmwareReadyNotifier` is in the IOKit registry (`add_haptics` in `kernel/iokit.cpp`).
- **Battery (`BatteryLink.java`).** Sends Android's battery readings over an app-private Unix
  socket. The kernel checks the peer UID and waits up to two seconds for a valid initial report
  when the app configures the socket. IOKit reads one report per request and notifies clients
  with active registrations when the gauge changes.
- **Boot screen & icon (`BootAnimation.java`, `tools/gen_logo.py`).** While iOS has no frame
  yet, displays the iDroid logo (an Android robot with an apple on its belly).
  `BootAnimation.java` animates the robot tipping its head open and the apple hopping in,
  currently disabled (`PanelView.ANIMATE`) so 60 FPS redraws do not compete for CPU during
  iOS boot. `tools/gen_logo.py` generates the launcher icon vectors and
  `assets/idroid-logo.svg`.
- **IPA installer (`InstallActivity.java`, `Installer.java`, `guest/installer/`).** Sharing
  or opening an `.ipa` with iDroid ("Install in iOS") unpacks the `.app` into an inbox in
  the root; the guest daemon `dev.idroid.installd` (`guest/installer/idroid-installd.m`)
  creates its containers, moves it in, and triggers an app database rebuild so it appears on
  the last Home Screen page. Only unencrypted apps run (App Store downloads are encrypted).

### Bluetooth discovery, pairing and GATT

On Android 12 or later with BLE, turn on **Settings → Bluetooth** in the
iPhone guest. Android asks for **Nearby devices** access on first use. If its
radio is off, Android asks whether to turn it on. Turning Bluetooth off in
iOS stops guest scans, the guest's GATT client and guest headset playback. Android's radio and
other connections stay on.
The firmware remembers the iOS switch across restarts.

With iPhone14,7 on 24B156, `--bluetooth-socket` publishes the radio module in
IOKit and selects the firmware's virtual H4 transport only for `bluetoothd`.
Safe mode and unsupported devices keep the idle VM path. The stock daemon
handles apps and their iOS permissions. On this build, Settings uses Classic
Inquiry in addition to LE scanning. A foreground inquiry can deliver real
BR/EDR sightings to the stock Settings list. The guest gets no direct access
to Android's controller or list of bonded devices.

Powering off in Settings resets and closes the transport. Reopening it sends
a one-byte `P` notice on its own connection. Only a foreground notice after
user input can open a permission prompt. The worker waits for a grant and
focus before serving a queued scan. If access is denied, the adapter becomes
unavailable, or the guest boots without access, the panel sends `B` through
the quick-actions FIFO. On a boot with `kern.idroid.bluetooth`, the installer
daemon uses the guest's BluetoothManager to request power off. It never
powers the guest on. No Android setting stores a second power state.

The panel accepts one connection per scan on a private Unix sequenced-packet
socket. Both ends check the peer UID. A silent connection requests LE reports.
Each report holds six address bytes in network order, address type, connectable
flag, signed RSSI and up to 62 bytes of legacy advertising and scan response
data. Android 12–14 lacks a public address-type API, so these releases use
the public-address encoding.

An `I` requests Classic discovery. Reports carry the address, Class of Device,
signed RSSI and UTF-8 name. During a radio search only named devices seen in this search are
reported, once each. On API 36.1 and later the panel checks the discovery
transport. Older releases only report the device type, so dual-mode devices
can be ambiguous. The controller constructs the HCI events locally, including
the name in Extended Inquiry Result. Inquiry Cancel, Reset, the response
limit and the guest's deadline all close the inquiry socket.

Android Classic discovery is system-wide. The panel skips it during another
discovery or a reported A2DP, headset or GATT connection. On API 37+ it also
checks bonded devices for active links. It stops its own request when Android
reports a connection. With one active A2DP output on Android 17 or later,
the panel can instead report just that encrypted output to the guest, with
a local RSSI placeholder of zero. It waits one inquiry interval so Settings
can subscribe on its first visit. Closing the socket cancels the wait.
To test radio discovery, put an accessory in discoverable mode before
opening **Settings → Bluetooth** with Android idle. Look for its name under
Devices. Leave and reopen the page for another scan.

On 24B156, opening **Settings → Bluetooth** enables page scan and starts
Inquiry in either order. When both are active the controller sends a
one-byte `V` on a separate connection. It sends `D` once the first Inquiry
completes so the Android dialog cannot interrupt the initial search. Page
scan ending, reset or power-off closes the connection. With a saved peer
Settings can cancel Inquiry on exit and leave page scan enabled. This also
ends the offer, except when `bluetoothd` suspends Inquiry to handle an
incoming pairing request. A search alone or an idle repeat cannot request
visibility.

After recent foreground input, with Classic support and an idle adapter,
the panel requests Nearby devices advertising access if needed and asks
Android to make the phone discoverable for 45 seconds. Once the user grants
permission, the panel waits for focus and rechecks the page and adapter.
Declining leaves the guest switch alone. To test, accept the system prompt
and look for the Android phone's existing name in another device's Bluetooth
settings. The phone keeps its Bluetooth identity. Android owns the timeout,
so visibility can outlast the page or even the guest.

#### Incoming Classic pairing

Keep the guest Bluetooth page open. From another device, select the
discoverable Android phone and pair. Check the code on both systems before
accepting. Android and the other device own the physical bond. Only after
Android reports a new bond can iOS ask to remember this peer. Accept that
prompt to add the peer to **My Devices**. Expect **Not Connected** once
the pairing exchange ends. There is no profile or data connection.

The visibility socket survives the temporary loss of focus during the
system dialogs. A positive activity result starts a bounded listener for
Bluetooth service broadcasts. It follows one device from unpaired through
bonding to bonded while the guest page stays open. Pairing must start
while the phone is discoverable. Android's bond broadcasts do not reliably
identify which side initiated pairing. A new pairing started by another
Android app during this window can therefore also prompt iOS to remember
that device. Check the peer before accepting. A pairing already in progress
has up to 45 seconds to finish without renewing visibility.
The panel checks the BR/EDR
bond on Android 17 and later. On older versions it requires a Classic
device or evidence of a BR/EDR link during this window. The panel sends
only this peer's address, Class of Device and name, only in the foreground.
It never reads a pairing code or approves an Android pairing request.

The virtual controller offers that peer to stock `bluetoothd` through an
incoming HCI Connection Request and Secure Simple Pairing. The remote name
can be read even if the peer did not appear during Inquiry. Guest consent
triggers a `?` on the same socket. The panel rechecks the bond and replies
`Y` only if it is still valid. Closing the socket or a 30-second timeout
aborts the exchange. A successful reply lets the controller create a
random guest-only link key. It allows one second for the daemon to
save the record before closing the temporary virtual link. A guest
Disconnect ends it immediately. The physical keys stay with Android and
the peer. Declining or forgetting the iOS record leaves that bond intact.
Removing the Android bond later does not erase the guest record.

#### Pair a Classic audio accessory from iOS

Outgoing pairing and audio require Android 17 (API 37) or later. The
panel needs per-transport bond and encryption information and the actual
output devices of a playing track. Earlier releases still support
discovery and the incoming pairing flow above.

1. Put an unpaired Classic A2DP headset in pairing mode with Android idle.
   Open **Settings → Bluetooth** on the virtual iPhone. Decline phone
   visibility if prompted. It is optional for outgoing pairing.
2. Tap the headset under **Other Devices** and confirm any Android pairing
   prompt for it. Once Android connects the media output, look for
   **Connected** under **My Devices** and check the iOS audio route.
3. To reconnect, connect the headset to Android first, then tap its saved
   row in iOS. If you forgot it only in iOS, reopen the page and tap it
   under **Other Devices**. Neither operation initiates a new Android bond.

Android selects the physical media route. The panel cannot force a
disconnected profile to connect. Keep the app in the foreground. Loss of
focus, a guest disconnect or a lost route ends the virtual link. Forgetting
the accessory in iOS leaves Android's bond intact.

HCI Create Connection closes the incoming offer and ends the panel's
inquiry. The controller sends `C` and the selected address on a fresh
socket. A new Android bond requires a named audio/video device reported
by the panel's own Classic search within 45 seconds and fresh input after
the sighting. The panel uses the observed Android device, checks the
adapter is idle and starts one BR/EDR bond. On success it sends `B` once.
This replaces the 45-second paging deadline on both sides with a 12-second
wait for Android to connect the selected A2DP output. Cancelling ends the
guest request. Android can still finish the physical pairing.

Only the selected device can complete this exchange. With an existing
Android bond, a tap after the local output report permits a new guest
association. Otherwise the panel sends `R` and the controller requires
a positive Link Key Request Reply from the guest. A new guest pairing
uses Secure Simple Pairing. For both paths the final `?` rechecks the
BR/EDR bond, encryption and unique A2DP output. The panel sends `A` and
the physical encryption key size. No Android key material crosses the socket.

On 24B156 the guest audio service and `bluetoothd` exchange A2DP data
through a Skywalk user pipe. The kernel supports one keyed instance for
these two services on Bluetooth-enabled boots. The two channels use
fixed-size packet rings backed by a private sequenced-packet socket.
The virtual controller reassembles ACL fragments and forwards complete
L2CAP packets. The panel provides SDP and an AVDTP sink for stereo or
joint-stereo SBC at 44.1 or 48 kHz. Media requires guest encryption.
The panel decodes the stream to PCM for an Android `AudioTrack` and checks
its actual routes before each write. Android controls encoding and
transmission to the physical headset. This covers media playback only.
There is no call audio, microphone, AVRCP or LE Audio support.

#### Low energy discovery

To test, use an iOS app with `NSBluetoothAlwaysUsageDescription`, allow
Bluetooth in iOS and start a CoreBluetooth scan from a button. Expect
`poweredOn` and, with nearby advertisers, `didDiscoverPeripheral` callbacks.
Turn Bluetooth off in iOS and check for `poweredOff`, then switch it on and
scan again without rebooting. Check Android's own adapter remains enabled.
The Settings list shows only eligible accessories. Android can filter some
beacons under `neverForLocation`.

The same HCI enable request occurs at startup and while idle. To limit radio
use, the panel serves a request only within two seconds of user input or
approval after the Home Screen is ready. It ignores requests shorter than
350 ms and allows three starts per transport per rolling thirty seconds, up
to ten seconds each. On 24B156 Settings requests 5.12-second inquiries. One
tap can start both LE and Classic discovery. Idle repeats do not restart the
radio scan. Losing focus or ending the request stops the scan. A delayed or
unattended app scan may return no results.

#### Outgoing LE data

A foreground iOS app can connect to one recently seen, connectable BLE
peripheral that advertises a custom 128-bit primary service. Start a scan
from a button, stop scanning on the matching result and call CoreBluetooth's
`connect(_:options:)`. Use `discoverServices` and `discoverCharacteristics`
to find the service and its values. For a round trip, have a Mac advertise
the service with `CBPeripheralManager`. Write a challenge with response,
read a fresh value from the Mac, then subscribe to notifications and send
each received value back in a write. Check the bytes on both sides. Cancel
the connection when done, including if the peripheral disappears during
setup. A new attempt needs a fresh scan.

On 24B156 the daemon uses a one-entry filter accept list and LE Extended
Create Connection. The controller sends `G`, the address in network order
and its type over a separate panel socket. The panel selects the actual
Android scan result from the last foreground scan, valid for 12 seconds
from scan start. It consumes that scan on selection, skips existing Android
GATT links and calls `connectGatt` without auto-connect. A `Y` reply requires
both a physical connection and a matching usable service. If setup fails,
Android releases its client. The virtual initiation remains cancellable as
if the peer were out of range. There are no automatic Android retries.

The panel maps the advertised services to a small ATT table on LE handle
2, separate from the temporary Classic pairing handle. The socket carries
one ATT packet per message. The bearer uses MTU 23 and supports reads,
writes with response and notifications (up to 20 bytes per write or
notification). Characteristic values come from Android GATT callbacks.
After a reconnect, cached accesses to reassigned handles and repeated
service/characteristic UUID pairs require fresh discovery.
The panel drops the client on loss of focus, disconnect, reset, a stalled
operation or 60 seconds of inactivity. System file transfer is unsupported.

## Guest networking

Darwin interface ioctls, routing sysctls and IOKit expose an Ethernet interface `en0`
at the same index (4) as NECP. `kernel/bsd_if.cpp` selects the source address with a
UDP connect which sends no traffic. The panel writes the default network's IPv4
addresses, masks, gateways and default route presence to `network-v4` beside the root.
If the active source is absent (for example on a stacked 464XLAT link), the kernel
queries Linux for that address and its route. A directly connected default route
identifies the link itself and has no IPv4 gateway.

In a shared log archive, `device.txt` reports the saved IPv4 default route as
`direct`, `via gateway` or `none` without including addresses. An empty snapshot
has no IPv4 records. Check the timestamp of `network-v4` in the file listing.
The snapshot can outlive the panel and does not establish Internet reachability.

Guest networking (`kernel/bsd_net.cpp`, `guest/dns/idroid-dns.c`) uses Android sockets and
the app's network access:

- Outbound access is enabled by default for every guest app and background service,
  including daemons started before an app is opened.
- An NECP descriptor is readable while any client has an unread path result.
  The process's epoll thread watches the panel's atomic replacement of `network-v4`
  through inotify and checks the effective IPv4 route again, even while clients are
  waiting. Its timer thread also checks every three seconds while clients exist,
  as the file can outlive the panel. A change of the route (its availability or
  the source address it selects) makes all their results unread again. Duplicates surviving a fork share the client and
  flow tables with the parent, along with the descriptor's readiness.
- The optional `idroid-dns` daemon uses Android's resolver for IPv4 lookups. It answers
  `Network.framework` on `com.apple.dnssd.service`. For libc's `getaddrinfo`, it answers
  `mDNSResponder` on the guest's private UDP port `127.0.0.1:53`. It starts at boot so a
  libc lookup can be the first request. If the private UDP listener fails to start,
  the daemon retries it every 10 seconds while continuing to serve DNS-SD over XPC.
- Once that socket is listening, the daemon publishes `en0`'s IPv4 and DNS service keys
  in configd's store. On iOS it also publishes the real en0 service's enabled proxy
  settings from `preferences.plist` to `State:/Network/Global/Proxies` for CFNetwork.
  When the user clears the proxy, `fwprep` mirrors the disabled dictionary to the
  synthetic service and `idroid-dns` removes the global key. A failed read or invalid
  service order leaves the previous value in place. The daemon's entitlement allows
  writes to all three keys. With a gateway, configd can select the primary service. On a
  direct route, the daemon publishes a supplemental resolver matching the root domain. It
  checks the link, IPv4, DNS and proxy keys every 10 seconds, including after a configd
  restart. Proxy publication is independent of IPv4/DNS publication. The macOS daemon
  leaves proxy management to macOS.
- Listening sockets accept connections from the device itself only (loopback), so firmware
  services that bind every interface (`lockdownd`, remote pairing) are not exposed on the
  Android device's network.
- A UDP socket bound to `127.0.0.1` at a port below 1024 (which Android does not let an app
  bind) is a local datagram socket in the boot's shared memory directory (`udp<port>`, beside
  the root or under `--scratch`), so other apps on the phone cannot reach it, as nothing
  outside an iPhone reaches its `127.0.0.1`. A UDP socket that sends or connects to such a
  port becomes one too, even before the port has a server (a datagram for a port with no
  server is dropped); the guest sees `127.0.0.1` addresses on both ends. Other loopback
  addresses and ports stay the host's. Such a socket cannot reach the network outside, and
  only its socket-level options apply. Run `IDROID_TARGET=app scripts/test-guest.sh loopdgram`
  on Android. Some devices deny the adb shell user filesystem socket binds.
- WebKit Networking falls back to TCP for HTTPS: IPv4 UDP port 443 attempts via `connectx`
  return `ENETUNREACH` because QUIC path migration requires NECP flow registrations not yet
  implemented in `ikernel`.

In launcher Settings for an iPhone or iPad, **Network diagnostics** first shows
Android's validation and VPN state. Only **Run check** asks the running guest's
`idroid-installd` to check IPv4 on `en0`, resolve `example.com.` with libc and
send a single HTTPS HEAD to `https://example.com/` even if libc returns no address.
URLSession can resolve independently. A lookup taking ten seconds or more still
ends the check before HTTPS. The session uses no cookies,
credentials or cache and declines redirects. The site can see the public source IP.
The guest writes one status byte per stage to a fresh private file beside the
root through `/dev/idroid-network-report`. The report contains no addresses.
An absent helper or a missing report leaves the guest status unknown.

To check DNS on a booted test system, build `tests/guest/dnslookup.c` with
`scripts/build-guest.sh`. Stage `build/guest/dnslookup` under `/usr/local/bin` and use
a one-boot launchd job like the one in `scripts/test-audio.sh`, with arguments
`/usr/local/bin/dnslookup example.com. 20`. The last argument delays the test by
20 seconds for configd. With network access it should print an IPv4 address and
`done`. It calls libc first, then checks the local DNS server's empty AAAA answer
and malformed names. A standalone guest does not run the system daemons.

## Host links (panel & audio)

- **Panel link (`kernel/hostlink.h`).** Served by the guest process owning the framebuffer
  (`backboardd`). The app's system serves it on a Unix socket in the app's private
  directory (`--panel-socket`, `files/panel.sock` for the phone), which only the app's own
  processes can reach, and checks each client's user (`SO_PEERCRED`). A system booted from
  the shell serves it on `127.0.0.1:27042` (`--panel-port`) for `tools/panel.py`; the app
  passes `--panel-port 0`, as a TCP port on the loopback interface is open to every program
  on the phone (#1521) and may be taken by another (#114). Frames (when the picture
  changes, at most 60 FPS on the CPU path, bounded by the configured display refresh rate),
  panel power state and the motion sensors' rates
  go out; touches, button events and sensor samples come in. Serves multiple clients
  simultaneously.
- **Audio link.** A second socket: `--audio-socket` (`files/audio.sock`), or TCP on the
  port after the panel's (`127.0.0.1:27043`). The driver in iOS's audio server
  (`guest/audio/idroid_audio.c`: an `AudioServerPlugIn` exposing an output device named
  `Speaker`, matching the firmware's built-in speaker routing) writes each mixed cycle to
  `/dev/idroid-audio` (a synthetic device exposed by `ikernel`), which streams 16-bit stereo
  48 kHz PCM to connected clients only while audio is playing. Everything above the driver
  (sessions, routing, volume, mixing) is unmodified iOS.

## Repository layout

| Path | What |
| --- | --- |
| `kernel/` | `ikernel` (C++20, static, Android arm64) |
| `kernel/entry.S`, `signals.cpp` | entering guest code; the signal path (`x18` and `TPIDR_EL0` switching) |
| `kernel/loader.cpp`, `commpage.cpp` | shared cache, `dyld`, executable, initial stack, commpages |
| `kernel/trap.cpp`, `bsd*.cpp`, `mach.cpp` | trap dispatch; BSD calls, `sysctl`, `proc_info`; Mach traps |
| `kernel/ipc.cpp`, `mig.cpp` | ports, rights, messages, port sets, timers; MIG routines of kernel objects |
| `kernel/fileport.cpp`, `pidfd.h` | file descriptor transfer through Mach ports and Android pidfd availability |
| `kernel/threads.cpp`, `kevent.cpp` | pthreads, the workqueue, semaphores; `kqueue`, `kevent`, workloops |
| `kernel/proc.cpp`, `shm.cpp`, `vm.cpp`, `memobj.cpp` | processes; the shared arena and its locks; the guest address space; memory entries |
| `kernel/iokit.cpp`, `iosurface.cpp`, `hostlink.cpp` | IOKit registry and user clients (framebuffer, HID, keybag); IOSurface; the panel link and the audio link |
| `kernel/isa_compat.cpp`, `pacga.cpp`, `codesign.cpp`, `gpu.cpp` | software fallbacks for missing Armv8.3 instructions (and the stubs that replace a trapping `pacga`); code-signing stubs; GPU IOKit transport |
| `kernel/gen/` | trap and MIG routine names, generated from XNU's tables (`tools/gen_*_names.py`) |
| `fw/` | `isa_census.py` (which instructions the firmware's cache uses) |
| `tools/fwprep/` | firmware preparation (Go), on device and host alike: AEA/APFS extraction, shared cache (`cache.go`), IOKit registry (`registry.go`), Data volume (`data.go`), launchd job cache (`launchd.go`); built by `scripts/build-fwprep.sh` |
| `tools/` | `panel.py` (panel and audio link client), `display-relay.c`, `gen_logo.py`, `gen_mig_names.py`, `gen_trap_names.py` |
| `guest/audio/` | speaker and actuator driver loaded by iOS's audio server (built with the iOS SDK, `arm64e`) |
| `guest/dns/` | IPv4 DNS bridge (`idroid-dns`) for libc and `Network.framework` (`scripts/build-dns.sh`) |
| `guest/installer/` | IPA installer daemon inside iOS (`scripts/build-installer.sh`) |
| `guest/camera/` | Camera2 capture provider for the D27 guest (`scripts/build-camera.sh`) |
| `guest/clipboard/` | on-demand plain-text clipboard helper between Android and iOS |
| `guest/location/` | location daemon: the host's fixes to `locationd` as a simulated location (`scripts/build-location.sh`) |
| `guest/maps/` | Maps widget snapshot adapter: MapKit draws in-process so Home Screen widgets are not a black surface (`scripts/build-installer.sh`) |
| `guest/panel/` | Core Motion plugin that publishes Android sensor samples to iOS (`idroid-sensors.dylib`, `scripts/build-installer.sh`) |
| `guest/share/` | IPA share sheet, Install app, and read-only Android folder in Files (`scripts/build-installer.sh`) |
| `gpu/` | hardware rendering: `gpu-host`, patches to `reims-vgpu` and `metal2vulkan`, Metal bundle compat stubs, device records, tests & perf scripts ([gpu/README.md](../gpu/README.md)) |
| `app/` | the Android app (`dev.idroid.panel`, plain Java + JNI) |
| `scripts/` | build, run, boot, demo, test, and symbolication scripts; `device.sh` defines `IDROID_TARGET` (`shell`, `app` or `local`) |
| `tests/guest/` | self-checking test programs that run as iOS processes (built with the iOS SDK, `arm64e`) |
| `tests/host/` | tests of `ikernel`'s own parts, run on the device |
| `docs/` | developer documentation and GPU engineering notes |
| `site/` | the website, [idroid.run](https://idroid.run/), published to GitHub Pages by `.github/workflows/site.yml` on pushes to `main` |
| `spikes/p0probe.c` | checks what a host allows (seccomp traps, PAuth keys, etc.) |
| `work/` *(ignored)* | firmware, root file system, prepared cache; under `work/src`, Apple's open sources for reference (`kernel/gen/` was made from [xnu](https://github.com/apple-oss-distributions/xnu) at `xnu-12377.1.9`) and `reims-vgpu`/`metal2vulkan` working copies |
| `build/` *(ignored)* | all build outputs |
