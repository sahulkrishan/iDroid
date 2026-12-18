// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/rand"
	"errors"
	"flag"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"time"

	"github.com/blacktop/go-plist"
)

// prepareData makes what the restore process makes on a device and the firmware image does
// not carry, in the Data volume (/private/var) of root and beside it. It may run again on
// a root that has booted (scripts/prepare-data.sh runs it before every boot from a
// computer): what the system has made since is kept, except where it says otherwise.
// lockscreen leaves the phone's lock screen as the firmware has it.
func prepareData(root, ikernel string, lockscreen bool) error {
	v := filepath.Join(root, "private/var")
	devID, err := ensureDeviceIdentity(root)
	if err != nil {
		return fmt.Errorf("device identity: %w", err)
	}
	// The xART gigalocker SEP makes at restore, named after the platform UUID (gethostuuid).
	if err := os.MkdirAll(filepath.Join(root, "private/xarts"), 0o755); err != nil {
		return err
	}
	if err := touch(filepath.Join(root, "private/xarts", devID.UUID+".gl")); err != nil {
		return err
	}
	for _, d := range []string{"tmp", "vm", "boot", "containers/Shared/SystemGroup", "containers/Data/System",
		"containers/Bundle/Application", "mobile/Library/Preferences", "mobile/Library/Caches", "mobile/Library/TCC", "mobile/Media",
		"root/Library/Preferences", "root/Library/Caches", "db/timezone", "run/lockdown", "logs/CrashReporter",
		"installd/Library/Caches", "keybags"} {
		if err := os.MkdirAll(filepath.Join(v, d), 0o755); err != nil {
			return err
		}
	}
	if err := os.Chmod(filepath.Join(v, "tmp"), 0o777|os.ModeSticky); err != nil {
		return err
	}
	if err := os.Chmod(filepath.Join(v, "keybags"), 0o700); err != nil {
		return err
	}
	localtime := filepath.Join(v, "db/timezone/localtime")
	os.Remove(localtime)
	if err := os.Symlink("/usr/share/zoneinfo/UTC", localtime); err != nil {
		return err
	}

	if err := makeDisk(root, ikernel); err != nil {
		return err
	}

	// The persona manifest restore leaves for usermanagerd: version 1, no users yet (it
	// treats that as a first boot after erase install). Kept where it is.
	persona := filepath.Join(v, "keybags/persona.kb")
	if _, err := os.Lstat(persona); os.IsNotExist(err) {
		if err := writePlist(persona, map[string]any{
			"UsePersonaManifestVersion": 1, "UsePersonaGenerationID": 1, "UserPersonaDictionary": map[string]any{}}); err != nil {
			return err
		}
	}
	// The Setup Assistant has run: what a device looks like after its first-boot setup
	// (SetupDone and friends in com.apple.purplebuddy), so SpringBoard goes to the Home
	// Screen instead of launching Setup. ForceNoBuddy is the firmware's own switch for the
	// mini buddies an update would queue. Written every time (the migrators rewrite this file).
	if err := writePlist(filepath.Join(v, "mobile/Library/Preferences/com.apple.purplebuddy.plist"), map[string]any{
		"SetupDone": true, "SetupFinishedAllSteps": true, "SetupState": "SetupUsingAssistant", "SetupVersion": 11,
		"ForceNoBuddy": true, "SetupLastExit": time.Date(2026, 12, 1, 0, 0, 0, 0, time.UTC), "setupMigratorVersion": 13,
		"HSA2UpgradeMiniBuddy3Ran": true, "PaymentMiniBuddy4Ran": true, "Language": "en-US", "Locale": "en_US"}); err != nil {
		return err
	}
	// A watch's setup is pairing with a phone, which there is none of here. ForceNoBuddy in
	// com.apple.nanobuddy is the firmware's own switch for it ("PSSetupAssistantNeedsToRun
	// is NO due to ForceNoBuddy", and the same for NanoRegistry's wish to pair and for the
	// paired sync): Carousel goes to the watch face.
	if isWatch(root) {
		if err := writePlist(filepath.Join(v, "mobile/Library/Preferences/com.apple.nanobuddy.plist"), map[string]any{
			"ForceNoBuddy": true, "SetupDone": true}); err != nil {
			return err
		}
	}
	// No lock screen: the phone is a window on an Android device, which has its own. With
	// SpringBoard's SBDontLockEver the boot ends at the Home Screen, the screen stays on (no
	// auto-lock) and the side button does not lock. Set as a managed preference of the user
	// (what a configuration profile would leave), not in com.apple.springboard.plist, which
	// SpringBoard rewrites.
	managed := filepath.Join(v, "Managed Preferences/mobile")
	if err := os.MkdirAll(managed, 0o755); err != nil {
		return err
	}
	// The glass clock can disappear when Notification Centre settles, even with
	// software rendering. Use SpringBoard's plain time style on both surfaces.
	prefs := map[string]any{"SBDisallowGlassTime": true}
	if !lockscreen {
		prefs["SBDontLockEver"] = true
	}
	if err := writePlist(filepath.Join(managed, "com.apple.springboard.plist"), prefs); err != nil {
		return err
	}
	// An 8-bit framebuffer (BGRA). The firmware's display has extended colour
	// (HasExtendedColorDisplay), so without this Core Animation composites into a deep one,
	// RGB10A8_2P_XR10 with its alpha in a plane of its own ('b3a8'; CADeviceUseCIF10): its
	// pipelines read that plane in place (luma_boost_lph, fixed_frag_lph_c), which a GPU
	// without VK_EXT_attachment_feedback_loop_layout cannot, and the display shows its 10-bit
	// words as 8-bit ones. Also written by the app at every boot (GuestFiles.java), for a
	// Data volume made before.
	if err := writePlist(filepath.Join(managed, ".GlobalPreferences.plist"), map[string]any{"CAEnableDeepFramebuffer": false}); err != nil {
		return err
	}
	if err := stageSystemApps(root); err != nil {
		if !errors.Is(err, errLaunchIndex) {
			return err
		}
		fmt.Fprintln(os.Stderr, "fwprep: LaunchServices index unavailable, deferring legacy app migration")
	}
	if err := markMigrated(root, v); err != nil {
		return err
	}
	if err := pruneLaunchdCache(root); err != nil {
		return err
	}
	if err := ensureOwnJobs(root); err != nil {
		return err
	}
	return disableDaemons(filepath.Join(v, "db/com.apple.xpc.launchd"), isWatch(root))
}

// Auto-removable optional wallpaper proxy apps (no Home Screen icons) that PosterBoard
// wakes up during boot and itself tries to offload via DownloadablePosterManager. Moved
// aside into /private/var/staged_system_apps/.pruned instead of living in /Applications.
var prunedPosterApps = map[string]bool{
	"AegirProxyApp.app":         true,
	"EmojiPoster.app":           true,
	"GradientPoster.app":        true,
	"KaleidoscopePosterApp.app": true,
	"PridePosterApp.app":        true,
	"UnityPosterApp.app":        true,
	"WeatherPosterApp.app":      true,
}

func moveReplace(src, dst string) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	if _, err := os.Lstat(dst); err == nil {
		if err := os.RemoveAll(dst); err != nil {
			return err
		}
	}
	return os.Rename(src, dst)
}

const mcmMetadataFile = ".com.apple.mobile_container_manager.metadata.plist"

func randomUUID() (string, error) {
	var b [16]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", err
	}
	b[6] = (b[6] & 0x0f) | 0x40
	b[8] = (b[8] & 0x3f) | 0x80
	return fmt.Sprintf("%08X-%04X-%04X-%04X-%012X", b[0:4], b[4:6], b[6:8], b[8:10], b[10:16]), nil
}

func appBundleID(appDir string) (string, error) {
	b, err := os.ReadFile(filepath.Join(appDir, "Info.plist"))
	if err != nil {
		return "", err
	}
	var info map[string]any
	if _, err := plist.Unmarshal(b, &info); err != nil {
		return "", err
	}
	id, _ := info["CFBundleIdentifier"].(string)
	if id == "" {
		return "", fmt.Errorf("missing CFBundleIdentifier")
	}
	return id, nil
}

// existingBundleContainers indexes bundle containers under /private/var/containers/Bundle/Application
// by their MCMMetadataIdentifier so re-staging an app updates its container instead of duplicating it.
func existingBundleContainers(bundlesDir string) map[string]string {
	existing := map[string]string{}
	entries, err := os.ReadDir(bundlesDir)
	if err != nil {
		return existing
	}
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		dir := filepath.Join(bundlesDir, e.Name())
		b, err := os.ReadFile(filepath.Join(dir, mcmMetadataFile))
		if err != nil {
			continue
		}
		var meta map[string]any
		if _, err := plist.Unmarshal(b, &meta); err == nil {
			if id, _ := meta["MCMMetadataIdentifier"].(string); id != "" {
				existing[id] = dir
			}
		}
	}
	return existing
}

func hasAppBundle(dir string) bool {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return false
	}
	for _, e := range entries {
		if strings.HasSuffix(e.Name(), ".app") && e.IsDir() {
			return true
		}
	}
	return false
}

func stageIntoBundleContainer(src, bundlesDir, bundleID string, existing map[string]string, replace bool) error {
	name := filepath.Base(src)
	if dir, ok := existing[bundleID]; ok {
		if !replace && hasAppBundle(dir) {
			return os.RemoveAll(src)
		}
		if err := moveReplace(src, filepath.Join(dir, name)); err != nil {
			return err
		}
		_ = os.Remove(filepath.Join(dir, "SerializedPlaceholder.ipa"))
		return nil
	}
	uuid, err := randomUUID()
	if err != nil {
		return err
	}
	dir := filepath.Join(bundlesDir, uuid)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	meta := map[string]any{
		"MCMMetadataActiveDPClass": -1,
		"MCMMetadataContentClass":  1,
		"MCMMetadataCreator":       "com.apple.mobile.installd",
		"MCMMetadataIdentifier":    bundleID,
		"MCMMetadataInfo": map[string]any{
			"com.apple.MobileInstallation.ContentProtectionClass": -1,
		},
		"MCMMetadataOwnership": map[string]any{
			"gid":     33,
			"mode":    "u+rwx,g+rx,o+rx",
			"uid":     33,
			"version": 1,
		},
		"MCMMetadataSchemaVersion": 1,
		"MCMMetadataUUID":          uuid,
		"MCMMetadataVersion":       11,
	}
	raw, err := plist.Marshal(meta, plist.BinaryFormat)
	if err != nil {
		_ = os.RemoveAll(dir)
		return err
	}
	if err := writeFileAtomic(filepath.Join(dir, mcmMetadataFile), raw); err != nil {
		_ = os.RemoveAll(dir)
		return err
	}
	if err := os.Rename(src, filepath.Join(dir, name)); err != nil {
		_ = os.RemoveAll(dir)
		return err
	}
	existing[bundleID] = dir
	return nil
}

var errLaunchIndex = errors.New("invalidate LaunchServices caches")

func clearLaunchServicesCaches(root string) error {
	guest, err := os.OpenRoot(root)
	if err != nil {
		return err
	}
	defer guest.Close()
	tree := guest.FS()
	for _, parent := range []string{
		"private/var/mobile/Containers/Data/InternalDaemon",
		"private/var/containers/Data/InternalDaemon",
		"private/var/containers/Data/System",
	} {
		dirs, err := fs.ReadDir(tree, parent)
		if err != nil && !os.IsNotExist(err) {
			return err
		}
		for _, dir := range dirs {
			if !dir.IsDir() {
				continue
			}
			cache := parent + "/" + dir.Name() + "/Library/Caches"
			files, err := fs.ReadDir(tree, cache)
			if err != nil && !os.IsNotExist(err) {
				return err
			}
			for _, file := range files {
				name := strings.TrimPrefix(file.Name(), "SystemDataOnly-")
				if !file.Type().IsRegular() || !strings.HasPrefix(name, "com.apple.LaunchServices-") ||
					!strings.HasSuffix(name, ".csstore") {
					continue
				}
				if err := guest.Remove(cache + "/" + file.Name()); err != nil && !os.IsNotExist(err) {
					return err
				}
			}
		}
	}
	return nil
}

// stageSystemApps moves removable system apps out of /private/var/staged_system_apps into
// bundle containers under /private/var/containers/Bundle/Application/<UUID>/ (matching how
// SystemAppMigrator installs them, but in O(1) via rename without copying ~1 GB through
// installd). Placing them in bundle containers instead of /Applications lets installd
// recognise them as removable system apps rather than built-in ones, so deleting them from
// the Home Screen destroys their containers, records SystemAppInstallState.plist, and
// persists across reboots (#403).
//
// Auto-removable wallpaper proxy apps in prunedPosterApps are moved aside into
// staged_system_apps/.pruned so PosterBoard does not spawn a boot-time extension burst.
// On roots staged by an older fwprep (which placed removable system apps in /Applications),
// placeholder-backed apps still in /Applications are migrated into bundle containers once
// and stale LaunchServices caches are cleared so lsd picks up their new container paths.
func stageSystemApps(root string) error {
	staged := filepath.Join(root, "private/var/staged_system_apps")
	pruned := filepath.Join(staged, ".pruned")
	apps := filepath.Join(root, "Applications")
	bundles := filepath.Join(root, "private/var/containers/Bundle/Application")
	placeholders := filepath.Join(root, "System/Library/AppPlaceholders")

	var existing map[string]string
	var indexErr error
	indexChecked := false
	stage := func(src string, replace bool) error {
		bundleID, err := appBundleID(src)
		if err != nil {
			return fmt.Errorf("read %s Info.plist: %w", filepath.Base(src), err)
		}
		// Invalidate once before the first legacy path disappears. If blocked,
		// still check each remaining Info.plist but move no legacy bundles.
		if !replace && !indexChecked {
			if err := clearLaunchServicesCaches(root); err != nil {
				indexErr = fmt.Errorf("%w: %w", errLaunchIndex, err)
			}
			indexChecked = true
		}
		if indexErr != nil {
			return nil
		}
		if existing == nil {
			existing = existingBundleContainers(bundles)
		}
		return stageIntoBundleContainer(src, bundles, bundleID, existing, replace)
	}

	if entries, err := os.ReadDir(staged); err == nil {
		for _, e := range entries {
			if !strings.HasSuffix(e.Name(), ".app") {
				continue
			}
			src := filepath.Join(staged, e.Name())
			if prunedPosterApps[e.Name()] {
				if err := moveReplace(src, filepath.Join(pruned, e.Name())); err != nil {
					return err
				}
				continue
			}
			if err := stage(src, true); err != nil {
				return err
			}
		}
	} else if !os.IsNotExist(err) {
		return err
	}

	for name := range prunedPosterApps {
		src := filepath.Join(apps, name)
		if _, err := os.Lstat(src); err == nil {
			if err := moveReplace(src, filepath.Join(pruned, name)); err != nil {
				return err
			}
		}
	}

	if entries, err := os.ReadDir(placeholders); err == nil {
		for _, e := range entries {
			name := e.Name()
			if !strings.HasSuffix(name, ".app") || prunedPosterApps[name] {
				continue
			}
			src := filepath.Join(apps, name)
			if fi, err := os.Lstat(src); err != nil || !fi.IsDir() {
				continue
			}
			if err := stage(src, false); err != nil {
				return err
			}
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	return indexErr
}

// markMigrated records the current firmware build as already migrated when no migration
// record exists yet. On a fresh install there is no prior user data to migrate; skipping
// DataMigrator avoids both SystemAppMigrator (the apps are already in /Applications) and
// SpringBoard.migrator's upfront snapshot rendering, while lsd builds its database and
// containermanagerd creates app containers on demand.
func markMigrated(root, v string) error {
	path := filepath.Join(v, "mobile/Library/Preferences/com.apple.migration.plist")
	if _, err := os.Lstat(path); err == nil {
		return nil
	}
	sysVer := filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist")
	b, err := os.ReadFile(sysVer)
	if err != nil {
		return fmt.Errorf("read SystemVersion.plist: %w", err)
	}
	var sv struct {
		ProductBuildVersion string `plist:"ProductBuildVersion"`
	}
	if _, err := plist.Unmarshal(b, &sv); err != nil {
		return fmt.Errorf("parse SystemVersion.plist: %w", err)
	}
	if sv.ProductBuildVersion == "" {
		return fmt.Errorf("SystemVersion.plist: missing ProductBuildVersion")
	}
	build := sv.ProductBuildVersion
	return writePlist(path, map[string]any{
		"DMLastMigrationResults": map[string]any{
			"buildVersion": build,
			"success":      true,
		},
		"DMUserDataDisposition": map[string]any{
			"EraseIsRapidReturnToService": false,
			"SyntheticDidUpgrade":         false,
			"buildVersion":                build,
		},
		"LastSystemVersion": build,
	})
}

// makeDisk makes the disk. IOKit publishes the phone's storage (disk0, its APFS container
// disk0s1 and the volumes), and devfs has its nodes; what disk0s1 holds is the image
// disks/disk0s1 beside the root. Restore formats the container: here the firmware's own
// newfs_apfs does, once (an image that is there is kept). The files live in the host
// directory, not in the image: the image is what a raw read of the disk sees, which is what
// the boot-time fsck checks.
func makeDisk(root, ikernel string) error {
	disks := filepath.Join(filepath.Dir(root), "disks")
	image := filepath.Join(disks, "disk0s1")
	if info, err := os.Stat(image); err == nil && info.Size() > 0 {
		return nil
	}
	if err := os.MkdirAll(disks, 0o755); err != nil {
		return err
	}
	f, err := os.Create(image)
	if err != nil {
		return err
	}
	err = f.Truncate(128 << 30) // sparse
	f.Close()
	if err != nil {
		return err
	}
	// A scratch directory of its own: a system booted on this root keeps its state in the
	// root's directory, and this run must not touch it.
	scratch := filepath.Join(filepath.Dir(root), "fwprep-scratch")
	os.RemoveAll(scratch)
	if err := os.MkdirAll(scratch, 0o755); err != nil {
		return err
	}
	cmd := exec.Command(ikernel, "--root", root, "--scratch", scratch, "--panel-port", "0",
		"/sbin/newfs_apfs", "-C", "-v", "System", "/dev/disk0s1")
	cmd.Dir = filepath.Dir(root)
	out, err := cmd.CombinedOutput()
	os.RemoveAll(scratch)
	magic := make([]byte, 4)
	if g, e := os.Open(image); e == nil {
		g.ReadAt(magic, 32)
		g.Close()
	}
	if string(magic) != "NXSB" {
		os.Remove(image)
		return fmt.Errorf("newfs_apfs did not format disk0s1 (%v): %s", err, lastLines(out, 10))
	}
	return nil
}

// disableDaemons turns off daemons backed by hardware drivers or sockets that do not exist
// here (SEP FairPlay DRM, IOWatchdog, NVMe panic log, CoreDevice TCP pairing): leaving them
// enabled makes launchd hold their MachServices while respawning them every 10 s, stalling
// clients such as appstored (45 s SystemAppMigrator timeout) and generating crash loops
// during boot. Labels the system has disabled itself are kept.
func disableDaemons(dir string, watch bool) error { return disableDaemonsBut(dir, watch, nil) }

// disableDaemonsBut leaves enabled the jobs a package's IOKit service brings back
// (iokitsvc.go, restoredJobs).
func disableDaemonsBut(dir string, watch bool, restored map[string]bool) error {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	path := filepath.Join(dir, "disabled.plist")
	disabled := map[string]any{}
	var old []byte
	if b, err := os.ReadFile(path); err == nil {
		old = b
		if _, err := plist.Unmarshal(b, &disabled); err != nil || disabled == nil {
			disabled = map[string]any{}
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	// What an earlier prune disabled, back on; then this device's, which a watch keeps of them.
	for _, label := range launchdReenabledLabels {
		delete(disabled, label)
	}
	for _, label := range disabledLabels(watch) {
		if restored[label] {
			delete(disabled, label)
			continue
		}
		disabled[label] = true
	}
	b, err := plist.MarshalIndent(disabled, plist.XMLFormat, "\t")
	if err != nil {
		return err
	}
	migrated := filepath.Join(dir, "disabled.migrated")
	// `fwprep job` runs before every boot: a current root is left as it is.
	if old != nil && bytes.Equal(old, b) {
		if _, err := os.Stat(migrated); err == nil {
			return nil
		}
	}
	if err := writeFileAtomic(path, b); err != nil {
		return err
	}
	return touch(migrated)
}

// touch makes an empty file where there is none, and gives it the time now.
func touch(path string) error {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY, 0o644)
	if err != nil {
		return err
	}
	f.Close()
	now := time.Now()
	return os.Chtimes(path, now, now)
}

// clearSetAside deletes what earlier boots left in dirs_cleaner. At every boot launchd has
// /usr/libexec/dirs_cleaner put new directories in the place of /tmp, /var/run, /var/mobile/tmp
// and /var/boot and move the old ones there; deleting them is left to CacheDelete's
// deleted_helper, when space runs short. A phone starts again every few weeks, iDroid's
// system whenever the app does, and each start added four directories that stayed. Only from
// before a boot: nothing in them is of use by then. What cannot be deleted is said on stderr and
// left for the next time: the system boots with it as well.
func clearSetAside(root string) {
	var errs []error
	for _, d := range []string{"private/var/dirs_cleaner", "private/var/mobile/dirs_cleaner"} {
		dir := filepath.Join(root, d)
		// A link is not followed: its target is a path of the guest's, not the host's.
		if st, err := os.Lstat(dir); err != nil || !st.IsDir() {
			continue
		}
		old, err := os.ReadDir(dir)
		if err != nil {
			errs = append(errs, err)
		}
		for _, e := range old {
			if err := os.RemoveAll(filepath.Join(dir, e.Name())); err != nil {
				errs = append(errs, err)
			}
		}
	}
	if err := errors.Join(errs...); err != nil {
		fmt.Fprintln(os.Stderr, "fwprep: dirs_cleaner not emptied:", err)
	}
}

func dataCmd(args []string) error {
	fl := flag.NewFlagSet("data", flag.ExitOnError)
	root := fl.String("root", "", "the root")
	ikernel := fl.String("ikernel", "", "ikernel, which runs the firmware's newfs_apfs for the disk")
	lockscreen := fl.Bool("lockscreen", false, "keep the phone's lock screen")
	fl.Parse(args)
	if *root == "" || fl.NArg() != 0 {
		usage()
	}
	if b, err := os.ReadFile(filepath.Join(*root, "System/Library/CoreServices/SystemVersion.plist")); err == nil &&
		bytes.Contains(b, []byte("macOS")) {
		return prepareMacOSData(*root)
	}
	if *ikernel == "" {
		usage()
	}
	if err := prepareData(*root, *ikernel, *lockscreen); err != nil {
		return err
	}
	clearSetAside(*root)
	return nil
}
