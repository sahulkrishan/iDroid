// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/hmac"
	"crypto/sha256"
	"crypto/sha512"
	"crypto/subtle"
	"encoding/binary"
	"fmt"
	"hash/fnv"
	"math"
	"os"
	"path/filepath"
	"reflect"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"time"

	"github.com/blacktop/go-plist"
)

func isMacTree(dt *dtNode) bool {
	m, _ := dt.prop("model")
	return strings.HasPrefix(cstr(m), "Mac")
}

func macVolumeUUID(bsd string) string {
	h := fnv.New32a()
	_, _ = h.Write([]byte("macos-" + bsd))
	return fmt.Sprintf("DAC0%08X-0000-4000-8000-000000000001", h.Sum32()%0xFFFFFFFF)
}

// buildMacRegistry builds the IOKit registry for an Apple Silicon Mac firmware.
// Display TimingElements and IOFBTransform are written with default geometry and synced at
// boot by ikernel (kernel/iokit.cpp:sync_display_timing) to match --panel and --refresh.
func buildMacRegistry(dt *dtNode) *regNode {
	return buildMacRegistryWithIdentity(dt, nil)
}

func buildMacRegistryWithIdentity(dt *dtNode, devID *deviceIdentity) *regNode {
	const displayUUID = "00000000-0000-0000-0000-000000000001"
	id := &ids{0x100000100}

	modelStr := macDevice
	if v, ok := dt.prop("model"); ok && cstr(v) != "" {
		modelStr = cstr(v)
	}
	compatBytes := []byte("J313AP\x00MacBookAir10,1\x00AppleARM\x00")
	if v, ok := dt.prop("compatible"); ok && len(v) > 0 {
		compatBytes = v
	}
	platName := cstr(compatBytes)
	if platName == "" {
		platName = "J313AP"
	}

	macFills := map[string][]byte{
		"serial-number":           []byte("C02MAC00IDRD\x00"),
		"mlb-serial-number":       []byte("C02MAC000000000AB\x00"),
		"region-info":             []byte("LL/A\x00"),
		"model-number":            []byte("MGN63\x00"),
		"regulatory-model-number": []byte("A2337\x00"),
		"config-number":           make([]byte, 16),
		"unique-chip-id":          u64(0x001A2B3C4D5E7001),
		"chip-id":                 u32(0x8103),
		"board-id":                u32(0x22),
		"mac-address-wifi0":       {0x02, 0xda, 0x7c, 0x00, 0x00, 0x01},
		"mac-address-bluetooth0":  {0x02, 0xda, 0x7c, 0x00, 0x00, 0x02},
		"mac-address-ethernet0":   {0x02, 0xda, 0x7c, 0x00, 0x00, 0x03},
		"local-mac-address":       {0x02, 0xda, 0x7c, 0x00, 0x00, 0x01},
	}
	if devID != nil {
		macFills = applyIdentityFills(macFills, devID)
	}

	macAdded := map[string][]kv{
		"sep": {{"sepfw-loaded", vData(u32(1))}},
		// Report an H10 SoC generation in IODeviceTree:/arm-io so MobileGestalt marks
		// buffer-compression unsupported and QuartzCore composites into 8-bit BGRA instead of
		// 2-plane 10-bit 'b3a8'.
		"arm-io": {{"soc-generation", vData("H10\x00")}},
		"chosen": {
			{"display-scale", vData(u32(2))},
			// 16-byte housing-color structure populated by iBoot from syscfg on Apple Silicon
			// Macs (version 1, enclosure color 2 = silver).
			{"housing-color", vData([]byte{1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0})},
			// Empty SysCfg v2 header ('SCfg', size=24, maxSize=24, version=0x00020002, flags=0, count=0).
			// Without it, libMobileGestalt falls back to IOServiceAddMatchingNotification for
			// AppleDiagnosticDataAccessReadOnly and stalls every AppKit process launch for 5 seconds.
			{"syscfg-v2-data", vData([]byte{
				'g', 'f', 'C', 'S',
				24, 0, 0, 0,
				24, 0, 0, 0,
				2, 0, 2, 0,
				0, 0, 0, 0,
				0, 0, 0, 0,
			})},
		},
	}

	var dtWalk func(n *dtNode) *regNode
	dtWalk = func(n *dtNode) *regNode {
		var props vDict
		for _, p := range n.props {
			if p.placeholder {
				if f, ok := macFills[p.name]; ok {
					props.set(p.name, vData(f))
				}
				continue
			}
			props.set(p.name, vData(p.value))
		}
		name := "device-tree"
		if v, ok := n.prop("name"); ok && cstr(v) != "" {
			name = cstr(v)
		}
		for _, e := range macAdded[name] {
			props.set(e.k, e.v)
		}
		r := &regNode{
			name:   name,
			class:  "IOService",
			chain:  base,
			planes: 2,
			props:  props,
			id:     id.take(),
		}
		for _, c := range n.children {
			v, _ := c.prop("name")
			if removed[cstr(v)] {
				continue
			}
			r.children = append(r.children, dtWalk(c))
		}
		return r
	}

	tree := dtWalk(dt)

	ioResources := service("IOResources", "IOResources", base, vDict{
		{"IOKit", vBool(true)},
		{"IOBSD", vBool(true)},
		{"IOConsoleUsers", vBool(true)},
	}, id)
	ioResources.children = []*regNode{
		service("AppleKeyStore", "AppleKeyStore", base, nil, id),
		{
			name:   "IOHIDSystem",
			class:  "IOHIDSystem",
			chain:  cat(base, "IOHIDSystem"),
			planes: 1,
			id:     id.take(),
			props: vDict{
				{"IOClass", vStr("IOHIDSystem")},
				{"IOProviderClass", vStr("IOResources")},
				{"IOUserClientClass", vStr("IOHIDParamUserClient")},
				{"HIDIdleTime", vNum(0)},
				{"HIDClickTime", vNum(500000000)},
				{"HIDKeyRepeat", vNum(83333333)},
				{"HIDInitialKeyRepeat", vNum(500000000)},
				{"HIDClickSpace", vData(append(u32(5), u32(5)...))},
				{"HIDParameters", vDict{
					{"HIDClickTime", vNum(500000000)},
					{"HIDKeyRepeat", vNum(83333333)},
					{"HIDInitialKeyRepeat", vNum(500000000)},
					{"HIDPointerAcceleration", vNum(0x10000)},
					{"HIDScrollAcceleration", vNum(0x10000)},
					{"HIDTrackpadAcceleration", vNum(0x10000)},
					{"HIDClickSpace", vData(append(u32(5), u32(5)...))},
				}},
			},
		},
	}

	services := []*regNode{
		service("AppleMobileFileIntegrity", "AppleMobileFileIntegrity", base, nil, id),
		service("IOPMrootDomain", "IOPMrootDomain", base, vDict{
			{"SleepSupported", vBool(false)},
			{"System Capabilities", vNum(0x1f)},
		}, id),
		service("IOSurfaceRoot", "IOSurfaceRoot", base, nil, id),
		service("AppleSEPManager", "AppleSEPManager", base, nil, id),
		service("IOKitDiagnostics", "IOKitDiagnostics", base, nil, id),
		service("IOUserServer", "IOUserServer", base, nil, id),
		batteryService(id),
	}

	// APFS storage hierarchy for macOS (System sealed + Data RW + Preboot + VM + iSC).
	media := []string{"IOMedia", "IOStorage", "IOService", "IORegistryEntry", "OSObject"}
	const apfsContent = "41504653-0000-11AA-AA11-00306543ECAC"
	roleValues := map[string]uint64{
		"System": 0x1, "User": 0x2, "Recovery": 0x4, "VM": 0x8, "Preboot": 0x10,
		"Installer": 0x20, "Data": 0x40, "Update": 0xC0, "xART": 0x100, "Hardware": 0x140,
	}
	volume := func(bsd, role, name string, writable, sealed bool, snapshot string) *regNode {
		parts := strings.Split(bsd, "s")
		minor, _ := strconv.Atoi(parts[len(parts)-1])
		sealedStr := "No"
		if sealed {
			sealedStr = "Yes"
		}
		props := vDict{
			{"BSD Name", vStr(bsd)}, {"RoleValue", vNum(roleValues[role])},
			{"BSD Major", vNum(1)}, {"BSD Minor", vNum(uint64(minor + 3))},
			{"Role", strs(role)}, {"FullName", vStr(name)}, {"UUID", vStr(macVolumeUUID(bsd))},
			{"Content", vStr(apfsContent)}, {"Writable", vBool(writable)}, {"Sealed", vStr(sealedStr)},
			{"Whole", vBool(false)}, {"Leaf", vBool(true)}, {"Removable", vBool(false)},
			{"Ejectable", vBool(false)}, {"Encrypted", vBool(false)}, {"Size", vNum(64 << 30)},
			{"Preferred Block Size", vNum(4096)}, {"Open", vBool(true)}, {"Status", vStr("Online")},
		}
		var kids []*regNode
		if snapshot != "" {
			kids = append(kids, &regNode{
				name: snapshot, class: "AppleAPFSSnapshot",
				chain: cat(media, "AppleAPFSSnapshot"), planes: 1, id: id.take(),
				props: vDict{
					{"BSD Name", vStr(bsd + "s1")}, {"Role", strs(role)},
					{"Content", vStr(apfsContent)}, {"Writable", vBool(false)},
				},
			})
		}
		return &regNode{
			name: name, class: "AppleAPFSVolume", chain: cat(media, "AppleAPFSVolume"),
			planes: 1, id: id.take(), props: props, children: kids,
		}
	}
	container := &regNode{
		name: "AppleAPFSContainer", class: "AppleAPFSContainer",
		chain:  []string{"AppleAPFSContainer", "IOStorage", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: id.take(),
		props: vDict{
			{"BSD Name", vStr("disk0s1")},
			{"Content", vStr("EF57347C-0000-11AA-AA11-00306543ECAC")},
			{"UUID", vStr("DAC00000-0000-4000-8000-0000000000C0")},
		},
		children: []*regNode{
			volume("disk0s1s1", "System", "Macintosh HD", false, true, "com.apple.os.update-0000000000000000"),
			volume("disk0s1s2", "Data", "Data", true, false, ""),
			volume("disk0s1s3", "Preboot", "Preboot", true, false, ""),
			volume("disk0s1s4", "VM", "VM", true, false, ""),
			volume("disk0s1s5", "Recovery", "Recovery", true, false, ""),
			volume("disk0s1s6", "Update", "Update", true, false, ""),
		},
	}
	const iscGUID = "69646961-6700-11AA-AA11-00306543ECAC"
	iscContainer := &regNode{
		name: "AppleAPFSContainer", class: "AppleAPFSContainer",
		chain:  []string{"AppleAPFSContainer", "IOStorage", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: id.take(),
		props: vDict{
			{"BSD Name", vStr("disk0s2")},
			{"Content", vStr("EF57347C-0000-11AA-AA11-00306543ECAC")},
			{"UUID", vStr("DAC00000-0000-4000-8000-0000000000C1")},
		},
		children: []*regNode{
			volume("disk0s2s1", "Preboot", "iSCPreboot", true, false, ""),
			volume("disk0s2s2", "xART", "xART", true, false, ""),
			volume("disk0s2s3", "Hardware", "Hardware", true, false, ""),
		},
	}
	physical := &regNode{
		name: "APPLE SSD", class: "IOMedia", chain: media, planes: 1, id: id.take(),
		props: vDict{
			{"BSD Name", vStr("disk0")}, {"Whole", vBool(true)}, {"Size", vNum(128 << 30)},
			{"BSD Major", vNum(1)}, {"BSD Minor", vNum(0)}, {"Preferred Block Size", vNum(4096)},
			{"Content", vStr("GUID_partition_scheme")},
		},
		children: []*regNode{
			{
				name: "Container", class: "IOMedia", chain: media, planes: 1, id: id.take(),
				props: vDict{
					{"BSD Name", vStr("disk0s1")},
					{"Content", vStr(strings.Replace(apfsContent, "41504653", "7C3457EF", 1))},
					{"Content Hint", vStr(strings.Replace(apfsContent, "41504653", "7C3457EF", 1))},
					{"BSD Major", vNum(1)}, {"BSD Minor", vNum(1)}, {"Preferred Block Size", vNum(4096)},
					{"Whole", vBool(false)}, {"Size", vNum(128 << 30)},
				},
				children: []*regNode{container},
			},
			{
				name: "iSCContainer", class: "IOMedia", chain: media, planes: 1, id: id.take(),
				props: vDict{
					{"BSD Name", vStr("disk0s2")},
					{"Content", vStr(iscGUID)},
					{"Content Hint", vStr(iscGUID)},
					{"BSD Major", vNum(1)}, {"BSD Minor", vNum(2)}, {"Preferred Block Size", vNum(4096)},
					{"Whole", vBool(false)}, {"Size", vNum(512 << 20)},
				},
				children: []*regNode{iscContainer},
			},
		},
	}
	services = append(services, physical)

	// HID services: desktop keyboard (0x01/0x06), trackpad pointer (0x01/0x02), consumer buttons (0x0C/0x01).
	services = append(services,
		hidService(id, "keyboard", "Apple Internal Keyboard", 0x01, 0x06, nil),
		hidService(id, "pointer", "Apple Internal Trackpad", 0x01, 0x02, nil),
		hidService(id, "buttons", "Buttons", 0x0C, 0x01, nil),
		hidService(id, "touchscreen", "Touchscreen", 0x0D, 0x04,
			vDict{{"DisplayIntegrated", vBool(true)}, {"displayUUID", vStr(displayUUID)}}),
	)

	var find func(n *regNode, name string) *regNode
	find = func(n *regNode, name string) *regNode {
		if n.name == name {
			return n
		}
		for _, c := range n.children {
			if r := find(c, name); r != nil {
				return r
			}
		}
		return nil
	}
	var drop func(n *regNode, name string)
	drop = func(n *regNode, name string) {
		kept := n.children[:0]
		for _, c := range n.children {
			if c.name != name {
				kept = append(kept, c)
			}
		}
		n.children = kept
		for _, c := range n.children {
			drop(c, name)
		}
	}
	drop(tree, "wlan")
	drop(tree, "baseband")
	drop(tree, "dispext0")
	drop(tree, "dart-dispext0")

	if dispNode := find(tree, "disp0"); dispNode != nil {
		dispNode.children = append(dispNode.children, &regNode{
			name:   "disp0",
			class:  "IOMobileFramebufferShim",
			chain:  cat(base, "IOMobileFramebufferShim", "AppleCLCD2", "AppleCLCD", "IOMobileFramebufferAP", "IOMobileFramebuffer"),
			planes: 1,
			id:     id.take(),
			props: vDict{
				{"IOClass", vStr("IOMobileFramebufferShim")},
				{"IOProviderClass", vStr("AppleARMIODevice")},
				{"IOUserClientClass", vStr("IOMobileFramebufferUserClient")},
				{"IOMFBDisplayExternal", vBool(false)},
				{"IOMFBSupportsRotation", vBool(true)},
				{"IOMFBNumLayers", vDict{
					{"MaxNumLayers", vU32(2)},
					{"FullFrameRequired", vBool(false)},
				}},
				{"IOMFBRGBMultiPlaneSupportKey", vBool(true)},
				{"IOMFBRGBSupportsCursorOnSCLregionKey", vBool(true)},
				{"IOMFBMaxSrcPixels", vDict{
					{"MaxSrcBufferWidth", vU32(16384)},
					{"MaxSrcBufferHeight", vU32(16384)},
					{"MaxSrcRectWidth", vU32(5120)},
					{"MaxSrcRectTotal", vU32(5120 * 4096)},
					{"IOMFBMaxCompressedSizeInBytes", vU32(0)},
				}},
				{"IOFBTransform", vU32(0)},
				{"IOMFBUUID", vStr(displayUUID)},
				{"DisplayContainerID", vStr(displayUUID)},
				{"IOMFBDisplayRefresh", vU32(60)},
				{"Transport", vDict{
					{"Downstream", vStr("DisplayPort")},
					{"Upstream", vStr("DisplayPort")},
				}},
				{"DisplayAttributes", vDict{
					{"ProductAttributes", vDict{
						{"ManufacturerID", vStr("APP")},
						{"LegacyManufacturerID", vU32(0x0610)},
						{"ProductID", vU32(0xA050)},
						{"ProductName", vStr("Color LCD")},
						{"SerialNumber", vU32(0)},
						{"YearOfManufacture", vU32(2025)},
						{"WeekOfManufacture", vU32(1)},
						{"MaxHorizontalImageSize", vU32(13)},
						{"MaxVerticalImageSize", vU32(6)},
					}},
					{"DefaultColorSpaceIsSRGB", vBool(true)},
					{"Chromaticity", vDict{
						{"Red", vDict{{"X", vU32(41943)}, {"Y", vU32(21627)}}},
						{"Green", vDict{{"X", vU32(19661)}, {"Y", vU32(39322)}}},
						{"Blue", vDict{{"X", vU32(9830)}, {"Y", vU32(3932)}}},
					}},
					{"DefaultWhitePoint", vDict{{"X", vU32(20493)}, {"Y", vU32(21561)}}},
				}},
				{"ColorElements", vArray{
					vDict{
						{"ID", vU32(1)},
						{"PixelEncoding", vU32(0)},
						{"Depth", vU32(8)},
						{"Colorimetry", vU32(1)},
						{"EOTF", vU32(0)},
						{"DynamicRange", vU32(0)},
						{"Range", vU32(0)},
						{"Score", vU32(1)},
					},
				}},
				{"TimingElements", vArray{
					vDict{
						{"ID", vU32(1)},
						{"IsPreferred", vBool(true)},
						{"IsVirtual", vBool(false)},
						{"Score", vU32(1)},
						{"HorizontalAttributes", vDict{
							{"Active", vU32(2340)},
							{"Total", vU32(2420)},
							{"PreciseSyncRate", vU32(60 << 16)},
							{"SyncRate", vU32(60 << 16)},
						}},
						{"VerticalAttributes", vDict{
							{"Active", vU32(1080)},
							{"Total", vU32(1140)},
							{"PreciseSyncRate", vU32(60 << 16)},
							{"SyncRate", vU32(60 << 16)},
						}},
						{"ColorModes", vArray{vU32(1)}},
					},
				}},
			},
		})
	}

	platformSerial := "C02MAC00IDRD"
	platformUUID := "6B0E3C9A-DAC0-4F2A-9C11-DAC000000001"
	if devID != nil {
		platformSerial = devID.Serial
		platformUUID = devID.UUID
	}
	platform := &regNode{
		name:   platName,
		class:  "AppleARMPE",
		chain:  []string{"AppleARMPE", "IOPlatformExpertDevice", "IOPlatformExpert", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1,
		id:     id.take(),
		props: vDict{
			{"IOPlatformSerialNumber", vStr(platformSerial)},
			{"IOPlatformUUID", vStr(platformUUID)},
			{"model", vData(modelStr + "\x00")},
			{"compatible", vData(compatBytes)},
			{"IOPolledInterface", vStr("")},
		},
		children: services,
	}

	return &regNode{
		name:   "Root",
		class:  "IORegistryEntry",
		chain:  []string{"IORegistryEntry", "OSObject"},
		planes: 3,
		id:     0x100000100 - 1,
		props: vDict{
			{"IOKitBuildVersion", vStr("Darwin Kernel Version 27.2.0")},
			{"OSKernelCPUType", vU32(0x0100000C)},
			{"OSKernelCPUSubtype", vU32(2)},
			{"IORegistryPlanes", vDict{
				{"IOService", vStr("IOService")},
				{"IODeviceTree", vStr("IODeviceTree")},
			}},
		},
		children: []*regNode{ioResources, platform, tree},
	}
}

// pbkdf2SHA512 implements RFC 2898 PBKDF2-HMAC-SHA512 using only Go's standard library.
func pbkdf2SHA512(password, salt []byte, iter, keyLen int) []byte {
	const hLen = sha512.Size
	numBlocks := (keyLen + hLen - 1) / hLen
	out := make([]byte, 0, numBlocks*hLen)
	var blockIdx [4]byte
	for b := 1; b <= numBlocks; b++ {
		mac := hmac.New(sha512.New, password)
		mac.Write(salt)
		binary.BigEndian.PutUint32(blockIdx[:], uint32(b))
		mac.Write(blockIdx[:])
		u := mac.Sum(nil)
		t := make([]byte, hLen)
		copy(t, u)
		for i := 1; i < iter; i++ {
			mac.Reset()
			mac.Write(u)
			u = mac.Sum(u[:0])
			for j := range t {
				t[j] ^= u[j]
			}
		}
		out = append(out, t...)
	}
	return out[:keyLen]
}

func copyTreeIfMissing(src, dst string) error {
	return filepath.WalkDir(src, func(p string, d os.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(src, p)
		if err != nil {
			return err
		}
		target := filepath.Join(dst, rel)
		info, err := os.Lstat(p)
		if err != nil {
			return err
		}
		if info.Mode()&os.ModeSymlink != 0 {
			if _, err := os.Lstat(target); err == nil {
				return nil
			}
			link, err := os.Readlink(p)
			if err != nil {
				return err
			}
			_ = os.MkdirAll(filepath.Dir(target), 0o755)
			return os.Symlink(link, target)
		}
		if info.IsDir() {
			mode := info.Mode().Perm() | 0o700
			if err := os.MkdirAll(target, mode); err != nil {
				return err
			}
			return os.Chmod(target, mode)
		}
		if _, err := os.Lstat(target); err == nil {
			return nil
		}
		if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
			return err
		}
		return copyFile(p, target)
	})
}

func writePlistIfMissing(path string, v any) error {
	if _, err := os.Stat(path); err == nil {
		return nil
	}
	return writePlist(path, v)
}

func writeXMLPlist(path string, v any) error {
	b, err := plist.Marshal(v, plist.XMLFormat)
	if err != nil {
		return err
	}
	return os.WriteFile(path, b, 0o644)
}

var macCoreDaemons = map[string]bool{
	"com.apple.logd":                           true,
	"com.apple.notifyd":                        true,
	"com.apple.cfprefsd.xpc.daemon":            true,
	"com.apple.distnoted.xpc.daemon":           true,
	"com.apple.opendirectoryd":                 true,
	"com.apple.syslogd":                        true,
	"com.apple.configd":                        true,
	"com.apple.diskarbitrationd":               true,
	"com.apple.securityd":                      true,
	"com.apple.trustd":                         true,
	"com.apple.runningboardd":                  true,
	"com.apple.usermanagerd":                   true,
	"com.apple.WindowServer":                   true,
	"com.apple.hidd":                           true,
	"com.apple.logind":                         true,
	"com.apple.loginwindow":                    true,
	"com.apple.audio.coreaudiod":               true,
	"com.apple.UserEventAgent-System":          true,
	"com.apple.lsd":                            true,
	"com.apple.iconservices.iconservicesagent": true,
	"com.apple.iconservices.iconservicesd":     true,
	// Wi-Fi status comes from the host bridge; airportd starts on the IO80211Controller
	// match and publishes CoreWLAN's state.
	"com.apple.airportd": true,
}

// Jobs cut from boot. The Apple Intelligence services System Settings.app waits for from
// its pane (assistantd, intelligenceplatformd, contextstored, …) are deliberately absent
// from both lists below: macOS 27's GenerativeAssistantSettings, WritingToolsUI,
// GenerativeAssistantCommon and Archetype block performSetup() on an XPC reply from them,
// so cutting them out hangs the pane ("SWIFT TASK CONTINUATION MISUSE: performSetup()
// leaked its continuation"). Absent here they stay in the cache without RunAtLoad/
// KeepAlive/LaunchEvents, and launchd spawns them on demand through MachServices.
// airportd is kept by macCoreDaemons above so the Mac Wi-Fi host bridge can
// publish the Android network as an IO80211 controller.
// Keep softwareupdated on demand as well. With only mobile.softwareupdated,
// Safari repeatedly fails to connect to com.apple.softwareupdated and logs
// each failed scan to install.log even while showing a static local page.
// Telemetry (analyticsd, SubmitDiagInfo, replayd) stays cut: the pane does not wait for it.
var macDisabledDaemons = map[string]bool{
	"com.apple.DumpPanic":                        true,
	"com.apple.DumpPanicRecoveryOS":              true,
	"com.apple.watchdogd":                        true,
	"com.apple.fairplayd":                        true,
	"com.apple.AppleQEMUGuestAgent":              true,
	"com.apple.analyticsd":                       true,
	"com.apple.osanalytics.osanalyticshelper":    true,
	"com.apple.systemstats.daily":                true,
	"com.apple.systemstats.analysis":             true,
	"com.apple.mobileassetd":                     true,
	"com.apple.wifid":                            true,
	"com.apple.wifiFirmwareLoader":               true,
	"com.apple.bluetoothd":                       true,
	"com.apple.CommCenter":                       true,
	"com.apple.locationd":                        true,
	"com.apple.cloudd":                           true,
	"com.apple.apsd":                             true,
	"com.apple.backupd":                          true,
	"com.apple.homed":                            true,
	"com.apple.spotlightknowledged":              true,
	"com.apple.mds":                              true,
	"com.apple.mds_stores":                       true,
	"com.apple.mds_spindump":                     true,
	"com.apple.scsid":                            true,
	"com.apple.IOMFB_bics_daemon":                true,
	"com.apple.thermalmonitord":                  true,
	"com.apple.peakpowermanagerd":                true,
	"com.apple.corebrightnessd":                  true,
	"com.apple.corerepaird":                      true,
	"com.apple.remoted":                          true,
	"com.apple.CSCSupportd":                      true,
	"com.apple.clocksyncd":                       true,
	"com.apple.AppSSODaemon":                     true,
	"com.apple.AppSSOAgent.login":                true,
	"com.apple.timed":                            true,
	"com.apple.colorsyncd":                       true,
	"com.apple.AMPDeviceDiscoveryAgent":          true,
	"com.apple.Siri.agent":                       true,
	"com.apple.sirittsd":                         true,
	"com.apple.SiriTTSTrainingAgent":             true,
	"com.apple.sysextd":                          true,
	"com.apple.mdmclient.daemon":                 true,
	"com.apple.mdmclient.daemon.runatboot":       true,
	"com.apple.systemkeychain":                   true,
	"com.apple.metadata.mds":                     true,
	"com.apple.metadata.mds.index":               true,
	"com.apple.metadata.mds.scan":                true,
	"com.apple.metadata.mds.spindump":            true,
	"com.apple.postfix.master":                   true,
	"com.apple.postfix.newaliases":               true,
	"com.apple.findmymacd":                       true,
	"com.apple.biometrickitd":                    true,
	"com.apple.fairplaydeviceidentityd":          true,
	"com.apple.usbmuxd":                          true,
	"com.apple.AirPlayXPCHelper":                 true,
	"com.apple.GameController.gamecontrollerd":   true,
	"com.apple.gamepolicyd":                      true,
	"com.apple.cmio.VDCAssistant":                true,
	"com.apple.cmio.iOSScreenCaptureAssistant":   true,
	"com.apple.cmio.registerassistantservice":    true,
	"com.apple.cmio.uvcassistantextension":       true,
	"com.apple.cmio.videodriverkithostextension": true,
	"com.apple.CryptoTokenKit.ahp":               true,
	"com.apple.ctkd":                             true,
	"com.apple.PerfPowerServices":                true,
	"com.apple.PerfPowerServicesExtended":        true,
	"com.apple.powerexperienced":                 true,
	"com.apple.PowerUIAgent":                     true,
	"com.apple.symptomsd":                        true,
	"com.apple.symptomsd-diag":                   true,
	"com.apple.spindump":                         true,
	"com.apple.SubmitDiagInfo":                   true,
	"com.apple.suhelperd":                        true,
	"com.apple.dasd":                             true,
	"com.apple.coreduetd":                        true,
	"com.apple.biomed":                           true,
	"com.apple.ospredictiond":                    true,
}

// Core user-session LaunchAgents that keep RunAtLoad/KeepAlive verbatim for LoginWindow
// and Aqua Desktop. Every other non-disabled LaunchAgent has RunAtLoad/KeepAlive/LaunchEvents
// stripped so it only spawns on demand via MachServices instead of launching ~180 idle cloud
// and AI agents at login.
var macCoreAgents = map[string]bool{
	"com.apple.Dock":                 true,
	"com.apple.Dock.agent":           true,
	"com.apple.Finder":               true,
	"com.apple.WindowManager":        true,
	"com.apple.WindowManager.agent":  true,
	"com.apple.SystemUIServer":       true,
	"com.apple.SystemUIServer.agent": true,
	// macOS 27 moved the menu bar's status-item host (including third-party
	// NSStatusItem scenes) into MenuBarAgent.  Its LaunchAgent is conditional on
	// MenuBarQFA, which enableMacMenuBarHost keeps enabled.
	"com.apple.MenuBarAgent":                               true,
	"com.apple.controlcenter":                              true,
	"com.apple.controlcenter.PreloginSystemBannerRenderer": true,
	// Wi-Fi status UI; its KeepAlive PathState fires when airportd creates /private/var/run/wifi.
	"com.apple.wifi.WiFiAgent":                 true,
	"com.apple.notificationcenterui":           true,
	"com.apple.notificationcenterui.agent":     true,
	"com.apple.UserEventAgent-Aqua":            true,
	"com.apple.UserEventAgent-LoginWindow":     true,
	"com.apple.cfprefsd.xpc.agent":             true,
	"com.apple.distnoted.xpc.agent":            true,
	"com.apple.pboard":                         true,
	"com.apple.fontd":                          true,
	"com.apple.fontd.useragent":                true,
	"com.apple.iconservices.iconservicesagent": true,
	"com.apple.imklaunchagent":                 true,
	"com.apple.TextInputMenuAgent":             true,
	"com.apple.TextInputSwitcher":              true,
	"com.apple.talagent":                       true,
	"com.apple.coreservices.uiagent":           true,
	"com.apple.coreservices.sharedfilelistd":   true,
	"com.apple.lsd":                            true,
	"com.apple.tccd":                           true,
	"com.apple.trustd.agent":                   true,
	"com.apple.secinitd":                       true,
	"com.apple.CoreAuthentication.agent":       true,
	"com.apple.wallpaper":                      true,
	"com.apple.wallpaper.agent":                true,
	// WidgetKit's timeline daemon. Without it, desktop widgets have no entry to draw and
	// stay blank white cards. Keep its original event triggers as well.
	"com.apple.chronod": true,
}

// Cloud, Siri/AI, and hardware-only agents that consume gigabytes of RAM or
// crash-loop in the guest even when poked on demand.
// com.apple.chronod is deliberately absent: it is required by WidgetKit and lives in
// macCoreAgents above.
var macDisabledAgents = map[string]bool{
	// On macOS 27.2.1, siriactionsd exits with status 1 during WFSandboxEnter
	// before it can serve VoiceShortcuts. Publishing the on-demand endpoint
	// makes launchd retry every 10 s and AppKit wait 3 s for Services on a
	// Finder reveal. Keep this Mac-only until its sandbox is supported.
	"com.apple.siriactionsd":                                 true,
	"dev.idroid.macos.desktop":                               true,
	"com.apple.Siri":                                         true,
	"com.apple.Siri.agent":                                   true,
	"com.apple.siriknowledged":                               true,
	"com.apple.sirittsd":                                     true,
	"com.apple.SiriTTSTrainingAgent":                         true,
	"com.apple.intelligenceflowd":                            true,
	"com.apple.visualintelligenced":                          true,
	"com.apple.callintelligenced":                            true,
	"com.apple.campo":                                        true,
	"com.apple.SoftwareUpdateNotificationManager":            true,
	"com.apple.softwareupdate_notify_agent":                  true,
	"com.apple.sharingd":                                     true,
	"com.apple.cloudd":                                       true,
	"com.apple.bird":                                         true,
	"com.apple.itunescloudd":                                 true,
	"com.apple.findmydevice-user-agent":                      true,
	"com.apple.findmylocateagent":                            true,
	"com.apple.icloud.findmydeviced.findmydevice-user-agent": true,
	"com.apple.icloud.searchpartyuseragent":                  true,
	"com.apple.searchpartyd":                                 true,
	"com.apple.identityservicesd":                            true,
	"com.apple.imagent":                                      true,
	"com.apple.callservicesd":                                true,
	"com.apple.telephonyutilities.callservicesd":             true,
	"com.apple.CommCenter-osx":                               true,
	"com.apple.remindd":                                      true,
	"com.apple.suggestd":                                     true,
	"com.apple.AppSSOAgent":                                  true,
	"com.apple.CoreLocationAgent":                            true,
	"com.apple.AirPlayUIAgent":                               true,
	"com.apple.rapportd":                                     true,
	"com.apple.audioaccessoryd":                              true,
	"com.apple.routined":                                     true,
	"com.apple.amsaccountsd":                                 true,
	"com.apple.amsengagementd":                               true,
	"com.apple.appleaccountd":                                true,
	"com.apple.parsecd":                                      true,
	"com.apple.linkd":                                        true,
	"com.apple.transparencyd":                                true,
	"com.apple.ScreenTimeAgent":                              true,
	"com.apple.knowledge-agent":                              true,
	"com.apple.photoanalysisd":                               true,
	"com.apple.mediaanalysisd":                               true,
	"com.apple.photolibraryd":                                true,
	"com.apple.askpermissiond":                               true,
	"com.apple.AskPermissionUI":                              true,
	"com.apple.assistant_cdmd":                               true,
	"com.apple.siriappintentsd":                              true,
	"com.apple.siriinferenced":                               true,
	"com.apple.BiomeAgent":                                   true,
	"com.apple.biomesyncd":                                   true,
	"com.apple.corespotlightd":                               true,
	"com.apple.corespotlightservice":                         true,
	"com.apple.managedcorespotlightd":                        true,
	"com.apple.spotlightknowledged.importer":                 true,
	"com.apple.spotlightknowledged.updater":                  true,
	"com.apple.findmy.findmylocateagent":                     true,
	"com.apple.findmymacmessenger":                           true,
	"com.apple.ScreenTimeSettingsAgent":                      true,
	"com.apple.UsageTrackingAgent":                           true,
	"com.apple.commerce":                                     true,
	"com.apple.synapse.contentlinkingd":                      true,
	"com.apple.ap.promotedcontentd":                          true,
	"com.apple.appleseed.seedusaged":                         true,
	"com.apple.appleseed.seedusaged.postinstall":             true,
	"com.apple.StatusKitAgent":                               true,
	"com.apple.PowerUIAgent":                                 true,
	"com.apple.replayd":                                      true,
	"com.apple.syncdefaultsd":                                true,
	"com.apple.sociallayerd":                                 true,
	"com.apple.SecureBackupDaemon":                           true,
	"com.apple.coreservices.useractivityd":                   true,
	"com.apple.coreservices.UASharedPasteboardProgressUI":    true,
	"com.apple.dmd":                                          true,
	"com.apple.ManagedSettingsAgent":                         true,
	"com.apple.cmio.ContinuityCaptureAgent":                  true,
	"com.apple.CryptoTokenKit.ahp.agent":                     true,
	"com.apple.ctkd":                                         true,
	"com.apple.GameController.gamecontrolleragentd":          true,
	"com.apple.spindump_agent":                               true,
	"com.apple.symptomsd-diag.agent":                         true,
	"com.apple.accessibility.axassetsd":                      true,
}

func macJobProgram(job map[string]any) string {
	if p, ok := job["Program"].(string); ok && p != "" {
		return p
	}
	if args, ok := job["ProgramArguments"].([]any); ok && len(args) > 0 {
		if s, ok := args[0].(string); ok {
			return s
		}
	}
	return ""
}

const macLaunchdPruneVersion = "mac-12\n"

// enableMacMenuBarHost enables the macOS 27 MenuBarAgent.  Its LaunchAgent carries a
// feature-flag Disabled condition for MenuBarQFA; with the flag off launchd keeps the job
// out, the right-side menu bar falls back to a partially working host, and third-party
// AppKit NSStatusItem scenes never appear.  New roots are seeded in prepareMacOSData;
// existing roots get the same state when the prune version advances.
func enableMacMenuBarHost(root string) error {
	dir := filepath.Join(root, "Library/Preferences/FeatureFlags/Domain")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	return writeXMLPlist(filepath.Join(dir, "MenuBar.plist"), map[string]any{
		"MenuBarQFA": map[string]any{"Enabled": true},
	})
}

// applyMacLaunchdPruning prunes System launchd jobs, removes legacy desktop backdrop
// helper artifacts on upgrade, and writes the prune version stamp only once all writes succeed.
func applyMacLaunchdPruning(root string) error {
	oldMask := syscall.Umask(0)
	defer syscall.Umask(oldMask)

	if err := enableMacMenuBarHost(root); err != nil {
		return err
	}
	if err := pruneMacLaunchd(root); err != nil {
		return err
	}
	if err := disableMacBluetoothAudioPlugin(root); err != nil {
		return err
	}
	if err := consolidateMacXPCInfoPlists(root); err != nil {
		return err
	}
	if err := removeLegacyMacDesktopBackdrop(root); err != nil {
		return err
	}
	stampPath := filepath.Join(root, "System/Library/xpc/.launchd.pruned")
	if err := writeFileAtomic(stampPath, []byte(macLaunchdPruneVersion)); err != nil {
		return err
	}
	return os.Chmod(stampPath, 0o444)
}

// Per-client XPC services that accumulate 20+ concurrent copies under ikernel (consuming
// >1.5 GiB RSS across CascadeSets and AudioToolbox) when kept at ServiceType=Application.
// Switching them to User scopes them to one shared instance per session.
var macConsolidatedXPCs = map[string]bool{
	"com.apple.SetStoreUpdateService":    true,
	"com.apple.audio.SandboxHelper":      true,
	"com.apple.audio.ComponentTagHelper": true,
	"com.apple.audio.InfoHelper":         true,
}

// x86-64-only XPC bundles shipped in the Universal macOS image that always fail with
// ENOEXEC (errno 8) on arm64 hosts.
var macDroppedX86XPCs = map[string]bool{
	"com.apple.audio.CarbonComponentScanner.x86-64":                true,
	"com.apple.audio.AUHostingService.x86-64":                      true,
	"com.apple.automator.actionLoader.x86_64":                      true,
	"com.apple.systempreferences.legacyLoader.x86_64":              true,
	"com.apple.appkit.xpc.LegacyExternalColorPickerService.x86_64": true,
}

// consolidateMacXPCInfoPlists mirrors the ServiceType=User change onto the on-disk
// Info.plists alongside the SystemLibraryTreeState cache update in launchd.plist.
func consolidateMacXPCInfoPlists(root string) error {
	relPaths := []string{
		"System/Library/PrivateFrameworks/CascadeSets.framework/Versions/A/XPCServices/SetStoreUpdateService.xpc/Contents/Info.plist",
		"System/Library/Frameworks/AudioToolbox.framework/XPCServices/com.apple.audio.SandboxHelper.xpc/Contents/Info.plist",
		"System/Library/Frameworks/AudioToolbox.framework/XPCServices/com.apple.audio.ComponentTagHelper.xpc/Contents/Info.plist",
		"System/Library/Frameworks/AudioToolbox.framework/XPCServices/com.apple.audio.InfoHelper.xpc/Contents/Info.plist",
	}
	for _, rel := range relPaths {
		p := filepath.Join(root, rel)
		raw, err := os.ReadFile(p)
		if err != nil {
			if os.IsNotExist(err) {
				continue
			}
			return err
		}
		var doc map[string]any
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			continue
		}
		xpc, _ := doc["XPCService"].(map[string]any)
		if xpc == nil {
			continue
		}
		if cur, _ := xpc["ServiceType"].(string); cur == "User" {
			continue
		}
		xpc["ServiceType"] = "User"
		out, err := plist.Marshal(doc, plist.XMLFormat)
		if err != nil {
			return err
		}
		if err := writeFileAtomic(p, out); err != nil {
			return err
		}
		_ = os.Chmod(p, 0o444)
	}
	return nil
}

// pruneMacSystemLibraryTreeState updates the cached XPC service metadata inside launchd.plist's
// SystemLibraryTreeState (which macOS 27 launchd reads in preference to on-disk Info.plists).
func pruneMacSystemLibraryTreeState(doc map[string]any) {
	tree, ok := doc["SystemLibraryTreeState"].(map[string]any)
	if !ok {
		return
	}
	for _, rawEntry := range tree {
		entry, ok := rawEntry.(map[string]any)
		if !ok {
			continue
		}
		sbs, ok := entry["_serviceBundles"].([]any)
		if !ok || len(sbs) == 0 {
			continue
		}
		kept := sbs[:0]
		changed := false
		for _, rawSB := range sbs {
			sb, ok := rawSB.(map[string]any)
			if !ok {
				kept = append(kept, rawSB)
				continue
			}
			ip, _ := sb["_infoPlist"].(map[string]any)
			bid, _ := ip["CFBundleIdentifier"].(string)
			if macDroppedX86XPCs[bid] {
				changed = true
				continue
			}
			if macConsolidatedXPCs[bid] {
				if xpc, _ := ip["XPCService"].(map[string]any); xpc != nil {
					xpc["ServiceType"] = "User"
				}
			}
			kept = append(kept, rawSB)
		}
		if changed {
			entry["_serviceBundles"] = kept
		}
	}
}

// disableMacBluetoothAudioPlugin moves BTAudioHALPlugin.driver out of coreaudiod's
// HAL scan directory because com.apple.bluetoothd is pruned on macOS: otherwise the
// plugin spins at ~40% CPU and leaks XPC objects retrying bluetoothd with zero backoff.
func disableMacBluetoothAudioPlugin(root string) error {
	src := filepath.Join(root, "System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver")
	if _, err := os.Stat(src); err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	dstDir := filepath.Join(root, "System/Library/Audio/Plug-Ins/HAL.disabled")
	if err := os.MkdirAll(dstDir, 0o755); err != nil {
		return err
	}
	dst := filepath.Join(dstDir, "BTAudioHALPlugin.driver")
	if err := os.RemoveAll(dst); err != nil {
		return err
	}
	return os.Rename(src, dst)
}

// refreshMacLaunchd re-runs macOS launchd pruning on an existing root when the offline
// pruning rules change, without re-scanning the dyld shared cache.
func refreshMacLaunchd(root string) error {
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	if _, err := os.Stat(cachePath); err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	stampPath := filepath.Join(root, "System/Library/xpc/.launchd.pruned")
	if b, err := os.ReadFile(stampPath); err == nil && string(b) == macLaunchdPruneVersion {
		return nil
	}
	return applyMacLaunchdPruning(root)
}

const macInputJobKey = "/System/Library/LaunchAgents/dev.idroid.mac-input.plist"
const macInputProgram = "/usr/libexec/idroid-mac-input"

// The input source belongs to the logged-in user. Keep the on-disk agent and
// launchd's cached job in sync, including after re-pruning from .orig.
func syncMacInputJob(path string, jobs map[string]any, installed bool) (bool, error) {
	if !installed {
		_, changed := jobs[macInputJobKey]
		delete(jobs, macInputJobKey)
		if err := os.Remove(path); err != nil && !os.IsNotExist(err) {
			return false, err
		}
		return changed, nil
	}
	job := map[string]any{
		"Label":                  "dev.idroid.mac-input",
		"ProgramArguments":       []any{macInputProgram},
		"LimitLoadToSessionType": "Aqua",
		"RunAtLoad":              true,
	}
	b, err := plist.Marshal(job, plist.XMLFormat)
	if err != nil {
		return false, err
	}
	if prev, err := os.ReadFile(path); err != nil || !bytes.Equal(prev, b) {
		if err := writeFileAtomicMode(path, b, 0o444); err != nil {
			return false, err
		}
	}
	changed := !reflect.DeepEqual(jobs[macInputJobKey], job)
	jobs[macInputJobKey] = job
	return changed, nil
}

// Register the Mac binaries installed by GuestFiles in one pass over launchd's
// cache. dev.idroid.dns takes com.apple.dnssd.service over from mDNSResponder
// while installed. The input agent is independent of the DNS service.
func ensureMacGuestJobs(root string) error {
	oldMask := syscall.Umask(0)
	defer syscall.Umask(oldMask)

	const service = "com.apple.dnssd.service"
	dnsPlistPath := filepath.Join(root, "System/Library/LaunchDaemons/dev.idroid.dns.plist")
	mdnsPlistPath := filepath.Join(root, "System/Library/LaunchDaemons/com.apple.mDNSResponder.plist")

	_, binErr := os.Stat(filepath.Join(root, "usr/libexec/idroid-dns"))
	if binErr != nil && !os.IsNotExist(binErr) {
		return binErr
	}
	_, plistErr := os.Stat(dnsPlistPath)
	if plistErr != nil && !os.IsNotExist(plistErr) {
		return plistErr
	}
	inputPath := filepath.Join(root, macInputJobKey)
	input, inputErr := os.Lstat(filepath.Join(root, macInputProgram))
	if inputErr != nil && !os.IsNotExist(inputErr) {
		return inputErr
	}
	_, agentErr := os.Lstat(inputPath)
	if agentErr != nil && !os.IsNotExist(agentErr) {
		return agentErr
	}
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	raw, err := os.ReadFile(cachePath)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	// Older installations without either helper need no decoding or rewriting.
	hasInput := inputErr == nil || agentErr == nil || bytes.Contains(raw, []byte(macInputJobKey))
	if !hasInput && os.IsNotExist(binErr) && os.IsNotExist(plistErr) && !bytes.Contains(raw, []byte(dnsJobKey)) {
		return nil
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return err
	}
	lds, _ := doc["LaunchDaemons"].(map[string]any)
	if lds == nil {
		return nil
	}
	inputChanged := false
	if hasInput {
		inputChanged, err = syncMacInputJob(inputPath, lds, inputErr == nil && input.Mode().IsRegular())
		if err != nil {
			return err
		}
	}

	mdns, _ := lds[mdnsJobKey].(map[string]any)
	services, _ := mdns["MachServices"].(map[string]any)
	changed := false
	installed := false
	if services != nil && binErr == nil {
		installed = true
		job := map[string]any{
			"Label":            "dev.idroid.dns",
			"ProgramArguments": []any{"/usr/libexec/idroid-dns"},
			"UserName":         "root",
			"MachServices":     map[string]any{service: true},
			"RunAtLoad":        true,
			"KeepAlive":        true,
		}
		if services[service] != nil || !reflect.DeepEqual(lds[dnsJobKey], job) || plistErr != nil {
			delete(services, service)
			lds[dnsJobKey] = job
			changed = true
		}
	} else if services != nil {
		if lds[dnsJobKey] != nil || services[service] == nil || plistErr == nil {
			delete(lds, dnsJobKey)
			services[service] = true
			changed = true
		}
	}
	if !changed && !inputChanged {
		return nil
	}
	pruneMacSystemLibraryTreeState(doc)
	out, err := plist.Marshal(doc, plist.BinaryFormat)
	if err != nil {
		return err
	}
	if err := writeFileAtomic(cachePath, out); err != nil {
		return err
	}
	_ = os.Chmod(cachePath, 0o444)
	if !changed {
		return nil
	}

	ldDir := filepath.Join(root, "System/Library/LaunchDaemons")
	if info, err := os.Stat(ldDir); err == nil && info.IsDir() {
		if b, err := plist.Marshal(mdns, plist.XMLFormat); err == nil {
			if err := writeFileAtomic(mdnsPlistPath, b); err != nil {
				return err
			}
			_ = os.Chmod(mdnsPlistPath, 0o444)
		}
		if installed {
			b, err := plist.Marshal(lds[dnsJobKey], plist.XMLFormat)
			if err != nil {
				return err
			}
			if err := writeFileAtomic(dnsPlistPath, b); err != nil {
				return err
			}
			_ = os.Chmod(dnsPlistPath, 0o444)
		} else {
			if err := os.Remove(dnsPlistPath); err != nil && !os.IsNotExist(err) {
				return err
			}
		}
	}
	return nil
}

// pruneMacLaunchd trims hardware- and cloud-only Apple daemons from the offline system
// image's launchd cache and LaunchDaemons/LaunchAgents directories so boot stays responsive.
func pruneMacLaunchd(root string) error {
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	origPath := cachePath + ".orig"
	if _, err := os.Stat(origPath); os.IsNotExist(err) {
		raw, err := os.ReadFile(cachePath)
		if err != nil {
			return err
		}
		if err := os.WriteFile(origPath, raw, 0o644); err != nil {
			return err
		}
	}
	raw, err := os.ReadFile(origPath)
	if err != nil {
		return err
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return err
	}
	if lds, ok := doc["LaunchDaemons"].(map[string]any); ok {
		for key, rawJob := range lds {
			job, ok := rawJob.(map[string]any)
			if !ok {
				continue
			}
			label, _ := job["Label"].(string)
			baseLabel := strings.TrimSuffix(filepath.Base(key), ".plist")
			isAgent := strings.HasPrefix(key, "/System/Library/LaunchAgents/")
			// Preserve the firmware's activation daemon definition verbatim.
			if label == "com.apple.mobileactivationd" {
				continue
			}
			prog := macJobProgram(job)
			if isAgent {
				if macDisabledAgents[label] || macDisabledAgents[baseLabel] {
					delete(lds, key)
					continue
				}
			} else if macDisabledDaemons[label] {
				delete(lds, key)
				continue
			}
			if prog != "" {
				if _, err := os.Stat(filepath.Join(root, strings.TrimPrefix(prog, "/"))); err != nil {
					delete(lds, key)
					continue
				}
			}
			if label == "com.apple.WindowServer" {
				env, _ := job["EnvironmentVariables"].(map[string]any)
				if env == nil {
					env = map[string]any{}
					job["EnvironmentVariables"] = env
				}
				env["CA_DISABLE_SCL_CURSOR"] = "1"
			}
			if isAgent {
				if macCoreAgents[label] || macCoreAgents[baseLabel] {
					continue
				}
				delete(job, "RunAtLoad")
				delete(job, "KeepAlive")
				delete(job, "LaunchEvents")
				delete(job, "StartInterval")
				delete(job, "StartCalendarInterval")
				continue
			}
			if macCoreDaemons[label] {
				if label == "com.apple.syslogd" {
					le, _ := job["LaunchEvents"].(map[string]any)
					if le == nil {
						le = map[string]any{}
						job["LaunchEvents"] = le
					}
					if _, exists := le["com.apple.notifyd.matching"]; !exists {
						le["com.apple.notifyd.matching"] = map[string]any{
							"dev.idroid.notifyd.keep": map[string]any{
								"Notification": "dev.idroid.notifyd.keep",
							},
						}
					}
				}
				continue
			}
			delete(job, "RunAtLoad")
			delete(job, "KeepAlive")
			delete(job, "LaunchEvents")
		}
	}
	pruneMacSystemLibraryTreeState(doc)
	out, err := plist.Marshal(doc, plist.BinaryFormat)
	if err != nil {
		return err
	}
	if err := writeFileAtomic(cachePath, out); err != nil {
		return err
	}
	_ = os.Chmod(cachePath, 0o444)

	ldDir := filepath.Join(root, "System/Library/LaunchDaemons")
	ldOrig := ldDir + ".orig"
	if _, err := os.Stat(ldOrig); os.IsNotExist(err) {
		if info, err := os.Stat(ldDir); err == nil && info.IsDir() {
			if err := os.Rename(ldDir, ldOrig); err != nil {
				return err
			}
		}
	}
	if err := os.RemoveAll(ldDir); err != nil {
		return err
	}
	if err := os.MkdirAll(ldDir, 0o755); err != nil {
		return err
	}
	if lds, ok := doc["LaunchDaemons"].(map[string]any); ok {
		for key, rawJob := range lds {
			if !strings.HasPrefix(key, "/System/Library/LaunchDaemons/") {
				continue
			}
			base := filepath.Base(key)
			if base == "com.apple.mobileactivationd.plist" {
				if origBytes, err := os.ReadFile(filepath.Join(ldOrig, base)); err == nil {
					if err := os.WriteFile(filepath.Join(ldDir, base), origBytes, 0o444); err != nil {
						return err
					}
					continue
				}
			}
			b, err := plist.Marshal(rawJob, plist.XMLFormat)
			if err != nil {
				continue
			}
			if err := os.WriteFile(filepath.Join(ldDir, base), b, 0o444); err != nil {
				return err
			}
		}
	}

	if err := pruneMacLaunchDir(root, "System/Library/LaunchAgents", macCoreAgents, true); err != nil {
		return err
	}
	if err := pruneMacLaunchDir(root, "Library/Apple/System/Library/LaunchDaemons", macCoreDaemons, false); err != nil {
		return err
	}
	if err := pruneMacLaunchDir(root, "Library/Apple/System/Library/LaunchAgents", macCoreAgents, false); err != nil {
		return err
	}
	return nil
}

// pruneMacLaunchDir backs up relDir to relDir.orig on first run and rewrites it
// without disabled jobs and without auto-start keys on non-core jobs.
func pruneMacLaunchDir(root, relDir string, core map[string]bool, reabsorbDisabled bool) error {
	dir := filepath.Join(root, relDir)
	orig := dir + ".orig"
	if _, err := os.Stat(orig); os.IsNotExist(err) {
		if info, err := os.Stat(dir); err == nil && info.IsDir() {
			if reabsorbDisabled {
				// Re-absorb any plists moved to LaunchAgents.disabled by an earlier build.
				dis := dir + ".disabled"
				if disEntries, derr := os.ReadDir(dis); derr == nil {
					for _, e := range disEntries {
						_ = os.Rename(filepath.Join(dis, e.Name()), filepath.Join(dir, e.Name()))
					}
					_ = os.RemoveAll(dis)
				}
			}
			if err := os.Rename(dir, orig); err != nil {
				return err
			}
		}
	} else if err != nil {
		return err
	}
	origEntries, err := os.ReadDir(orig)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	if err := os.RemoveAll(dir); err != nil {
		return err
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	for _, e := range origEntries {
		if e.IsDir() || !strings.HasSuffix(e.Name(), ".plist") {
			continue
		}
		srcPath := filepath.Join(orig, e.Name())
		rawJob, err := os.ReadFile(srcPath)
		if err != nil {
			continue
		}
		baseLabel := strings.TrimSuffix(e.Name(), ".plist")
		if macDisabledDaemons[baseLabel] || macDisabledAgents[baseLabel] {
			continue
		}
		var job map[string]any
		if _, err := plist.Unmarshal(rawJob, &job); err != nil || job == nil {
			continue
		}
		label, _ := job["Label"].(string)
		if macDisabledDaemons[label] || macDisabledAgents[label] {
			continue
		}
		if prog := macJobProgram(job); prog != "" {
			if _, err := os.Stat(filepath.Join(root, strings.TrimPrefix(prog, "/"))); err != nil {
				continue
			}
		}
		dstPath := filepath.Join(dir, e.Name())
		// Never suppress XProtect security scan definitions in the Library/Apple overlay.
		if core[label] || core[baseLabel] ||
			strings.HasPrefix(label, "com.apple.XProtect") ||
			strings.HasPrefix(baseLabel, "com.apple.XProtect") ||
			strings.HasPrefix(label, "com.apple.Xprotect") ||
			strings.HasPrefix(baseLabel, "com.apple.Xprotect") {
			if err := os.WriteFile(dstPath, rawJob, 0o444); err != nil {
				return err
			}
			continue
		}
		delete(job, "RunAtLoad")
		delete(job, "KeepAlive")
		delete(job, "LaunchEvents")
		delete(job, "StartInterval")
		delete(job, "StartCalendarInterval")
		outJob, err := plist.Marshal(job, plist.XMLFormat)
		if err != nil {
			continue
		}
		if err := os.WriteFile(dstPath, outJob, 0o444); err != nil {
			return err
		}
	}
	return nil
}

// removeLegacyMacDesktopBackdrop cleans up the retired Ruby desktop backdrop helper
// and pre-scaled wallpaper left behind by roots prepared before native WallpaperAgent worked.
func removeLegacyMacDesktopBackdrop(root string) error {
	for _, rel := range []string{
		"System/Library/LaunchAgents/dev.idroid.macos.desktop.plist",
		"Library/LaunchAgents/dev.idroid.macos.desktop.plist",
		"Library/Application Support/iDroid/desktop-init.rb",
		"Library/Application Support/iDroid/wallpaper.jpg",
	} {
		if err := os.Remove(filepath.Join(root, rel)); err != nil && !os.IsNotExist(err) {
			return err
		}
	}
	// Remove the iDroid support directory only if empty.
	_ = os.Remove(filepath.Join(root, "Library/Application Support/iDroid"))
	return nil
}

const (
	macDefaultUser       = "darwin"
	macDefaultPassword   = "darwin"
	macPasswordHint      = "Password: darwin"
	macDarwinGUID        = "DAC00501-0000-4000-8000-000000000501"
	macAdminGroupGUID    = "DAC00080-0000-4000-8000-000000000080"
	macLoginHintStamp    = "System/Library/Caches/idroid/login-hint.version"
	macLoginHintVersion  = "1\n"
	macAdminGroupStamp   = "System/Library/Caches/idroid/admin-group.version"
	macAdminGroupVersion = "1\n"
	macSetuidStamp       = "System/Library/Caches/idroid/setuid-modes.version"
	macSetuidVersion     = "1\n"
)

func plistInt(v any) (int, bool) {
	switch n := v.(type) {
	case int:
		return n, true
	case int64:
		return int(n), true
	case uint64:
		if n > math.MaxInt {
			return 0, false
		}
		return int(n), true
	default:
		return 0, false
	}
}

func plistNonEmptyStringSlice(v any) bool {
	switch s := v.(type) {
	case []string:
		for _, item := range s {
			if item != "" {
				return true
			}
		}
	case []any:
		for _, item := range s {
			if str, ok := item.(string); ok && str != "" {
				return true
			}
		}
	}
	return false
}

func plistStringSlice(v any) []string {
	switch s := v.(type) {
	case []string:
		return append([]string(nil), s...)
	case []any:
		out := make([]string, 0, len(s))
		for _, item := range s {
			if str, ok := item.(string); ok {
				out = append(out, str)
			}
		}
		return out
	}
	return nil
}

// ensureMacAdminGroup makes the seeded local user an administrator (local group
// admin, GID 80), preserving existing members, once per root. Local group plists
// store member names under users and UUIDs under groupmembers; OpenDirectory
// exposes those as GroupMembership and GroupMembers. The stock %admin sudoers rule
// then gives darwin sudo with its login password.
func ensureMacAdminGroup(root string) error {
	stampPath := filepath.Join(root, macAdminGroupStamp)
	if b, err := os.ReadFile(stampPath); err == nil && string(b) == macAdminGroupVersion {
		return nil
	}

	const rel = "private/var/db/dslocal/nodes/Default/groups/admin.plist"
	path := filepath.Join(root, rel)
	rec := map[string]any{}
	raw, err := os.ReadFile(path)
	switch {
	case err == nil:
		if _, err := plist.Unmarshal(raw, &rec); err != nil {
			return fmt.Errorf("decode %s: %w", rel, err)
		}
		if rec == nil {
			rec = map[string]any{}
		}
	case os.IsNotExist(err):
		rec = map[string]any{
			"name":                  []string{"admin"},
			"realname":              []string{"Administrators"},
			"gid":                   []string{"80"},
			"passwd":                []string{"*"},
			"generateduid":          []string{macAdminGroupGUID},
			"record_daemon_version": []string{"10070000"},
		}
	default:
		return fmt.Errorf("read %s: %w", rel, err)
	}
	add := func(key, value string) {
		list := plistStringSlice(rec[key])
		for _, existing := range list {
			if existing == value {
				rec[key] = list
				return
			}
		}
		rec[key] = append(list, value)
	}
	add("users", macDefaultUser)
	add("groupmembers", macDarwinGUID)
	b, err := plist.Marshal(rec, plist.BinaryFormat)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	if err := writeFileAtomicMode(path, b, 0o644); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(stampPath), 0o755); err != nil {
		return err
	}
	return writeFileAtomic(stampPath, []byte(macAdminGroupVersion))
}

// ensureMacSetuidModes restores set-id bits that older fwprep extraction and system
// sealing dropped. Local group membership alone is not enough for sudo: /usr/bin/sudo
// must be setuid root, and ikernel emulates that exec transition.
func ensureMacSetuidModes(root string) error {
	stampPath := filepath.Join(root, macSetuidStamp)
	if b, err := os.ReadFile(stampPath); err == nil && string(b) == macSetuidVersion {
		return nil
	}
	type repair struct {
		rel  string
		mode os.FileMode
	}
	repairs := []repair{
		{"usr/bin/sudo", os.ModeSetuid | 0o511},
	}
	for _, r := range repairs {
		path := filepath.Join(root, r.rel)
		if _, err := os.Stat(path); err != nil {
			if os.IsNotExist(err) {
				continue
			}
			return err
		}
		if err := os.Chmod(path, r.mode); err != nil {
			return fmt.Errorf("chmod %s: %w", r.rel, err)
		}
	}
	if err := os.MkdirAll(filepath.Dir(stampPath), 0o755); err != nil {
		return err
	}
	return writeFileAtomic(stampPath, []byte(macSetuidVersion))
}

func refreshMacSetuidModes(root string) error {
	if !isMac(root) {
		return nil
	}
	return ensureMacSetuidModes(root)
}

// macUserMatchesPassword reports whether an OpenDirectory local user plist's
// SALTED-SHA512-PBKDF2 ShadowHashData matches password.
func macUserMatchesPassword(userRec map[string]any, password string) bool {
	var blobs [][]byte
	switch raw := userRec["ShadowHashData"].(type) {
	case [][]byte:
		blobs = raw
	case []any:
		for _, item := range raw {
			if b, ok := item.([]byte); ok {
				blobs = append(blobs, b)
			}
		}
	}
	for _, blob := range blobs {
		var shadow map[string]any
		if _, err := plist.Unmarshal(blob, &shadow); err != nil || shadow == nil {
			continue
		}
		pbkdf, _ := shadow["SALTED-SHA512-PBKDF2"].(map[string]any)
		if pbkdf == nil {
			continue
		}
		salt, _ := pbkdf["salt"].([]byte)
		entropy, _ := pbkdf["entropy"].([]byte)
		iter, ok := plistInt(pbkdf["iterations"])
		if !ok || iter <= 0 || iter > 1_000_000 || len(salt) == 0 || len(entropy) == 0 || len(entropy) > 256 {
			continue
		}
		got := pbkdf2SHA512([]byte(password), salt, iter, len(entropy))
		if subtle.ConstantTimeCompare(got, entropy) == 1 {
			return true
		}
	}
	return false
}

// applyMacLoginHint sets a visible LoginWindow banner (LoginwindowText) and an
// OpenDirectory password hint for the seeded "darwin" account once per root. It verifies
// that darwin's password is still "darwin" before touching either file and stamps
// login-hint.version so changing or clearing the banner later is respected.
func applyMacLoginHint(root string) error {
	stampPath := filepath.Join(root, macLoginHintStamp)
	if b, err := os.ReadFile(stampPath); err == nil && string(b) == macLoginHintVersion {
		return nil
	}

	oldMask := syscall.Umask(0)
	defer syscall.Umask(oldMask)

	darwinPlist := filepath.Join(root, "private/var/db/dslocal/nodes/Default/users/darwin.plist")
	rawUser, err := os.ReadFile(darwinPlist)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return fmt.Errorf("read darwin.plist: %w", err)
	}
	var userRec map[string]any
	if _, err := plist.Unmarshal(rawUser, &userRec); err != nil || userRec == nil {
		return fmt.Errorf("decode darwin.plist: %w", err)
	}

	if macUserMatchesPassword(userRec, macDefaultPassword) {
		lwPath := filepath.Join(root, "Library/Preferences/com.apple.loginwindow.plist")
		lwDict := map[string]any{}
		if rawLW, err := os.ReadFile(lwPath); err != nil {
			if !os.IsNotExist(err) {
				return fmt.Errorf("read com.apple.loginwindow.plist: %w", err)
			}
		} else {
			var existing map[string]any
			if _, err := plist.Unmarshal(rawLW, &existing); err != nil {
				return fmt.Errorf("decode com.apple.loginwindow.plist: %w", err)
			}
			if existing != nil {
				lwDict = existing
			}
		}

		if !plistNonEmptyStringSlice(userRec["hint"]) {
			userRec["hint"] = []string{macPasswordHint}
			b, err := plist.Marshal(userRec, plist.BinaryFormat)
			if err != nil {
				return err
			}
			if err := writeFileAtomicMode(darwinPlist, b, 0o600); err != nil {
				return err
			}
		}

		if _, hasText := lwDict["LoginwindowText"]; !hasText {
			lwDict["LoginwindowText"] = macPasswordHint
			if err := os.MkdirAll(filepath.Dir(lwPath), 0o755); err != nil {
				return err
			}
			b, err := plist.Marshal(lwDict, plist.BinaryFormat)
			if err != nil {
				return err
			}
			if err := writeFileAtomicMode(lwPath, b, 0o644); err != nil {
				return err
			}
		}
	}

	if err := os.MkdirAll(filepath.Dir(stampPath), 0o755); err != nil {
		return err
	}
	return writeFileAtomic(stampPath, []byte(macLoginHintVersion))
}

// refreshMacLoginHint applies the default LoginWindow password hint once to an existing macOS root.
func refreshMacLoginHint(root string) error {
	if !isMac(root) {
		return nil
	}
	return applyMacLoginHint(root)
}

const (
	macDefaultWallpaperRelPath = "System/Library/Desktop Pictures/.wallpapers/Sonoma Horizon/Sonoma Horizon.heic"
	macDefaultWallpaperURL     = "file:///System/Library/Desktop%20Pictures/.wallpapers/Sonoma%20Horizon/Sonoma%20Horizon.heic"
	macWallpaperStoreRelPath   = "Users/darwin/Library/Application Support/com.apple.wallpaper/Store/Index.plist"
	macWallpaperDefaultStamp   = "System/Library/Caches/idroid/wallpaper-default.version"
	macWallpaperDefaultVersion = "1\n"
)

func macWallpaperSectionIsLinkedDefault(v any) bool {
	sec, ok := v.(map[string]any)
	if !ok || sec == nil {
		return false
	}
	if typ, _ := sec["Type"].(string); typ != "linked" {
		return false
	}
	if _, has := sec["Desktop"]; has {
		return false
	}
	if _, has := sec["Idle"]; has {
		return false
	}
	linked, ok := sec["Linked"].(map[string]any)
	if !ok || linked == nil {
		return false
	}
	content, ok := linked["Content"].(map[string]any)
	if !ok || content == nil {
		return false
	}
	choices, ok := content["Choices"].([]any)
	if !ok || len(choices) != 1 {
		return false
	}
	first, ok := choices[0].(map[string]any)
	if !ok || first == nil {
		return false
	}
	prov, _ := first["Provider"].(string)
	return prov == "default"
}

// macWallpaperStoreIsSystemDefault reports whether Index.plist still selects only
// macOS's unmodified linked "default" provider (the 4K 10-bit HEVC Aerial video) with
// no per-Space, per-display, unlinked, or unrecognized customization.
func macWallpaperStoreIsSystemDefault(raw []byte) bool {
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil || doc == nil {
		return false
	}
	for _, key := range []string{"Spaces", "Displays"} {
		if v, exists := doc[key]; exists {
			m, ok := v.(map[string]any)
			if !ok || len(m) != 0 {
				return false
			}
		}
	}
	if !macWallpaperSectionIsLinkedDefault(doc["AllSpacesAndDisplays"]) {
		return false
	}
	if sysDef, exists := doc["SystemDefault"]; exists {
		if !macWallpaperSectionIsLinkedDefault(sysDef) {
			return false
		}
	}
	return true
}

func marshalMacStaticWallpaperIndex() ([]byte, error) {
	cfg, err := plist.Marshal(map[string]any{
		"type": "imageFile",
		"url": map[string]any{
			"relative": macDefaultWallpaperURL,
		},
	}, plist.BinaryFormat)
	if err != nil {
		return nil, err
	}
	now := time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)
	choice := map[string]any{
		"Provider":      "com.apple.wallpaper.choice.image",
		"Files":         []any{},
		"Configuration": cfg,
	}
	section := map[string]any{
		"Type": "linked",
		"Linked": map[string]any{
			"LastSet": now,
			"LastUse": now,
			"Content": map[string]any{
				"Choices":             []any{choice},
				"Shuffle":             "$null",
				"EncodedOptionValues": "$null",
			},
		},
	}
	return plist.Marshal(map[string]any{
		"AllSpacesAndDisplays": section,
		"SystemDefault":        section,
		"Spaces":               map[string]any{},
		"Displays":             map[string]any{},
	}, plist.BinaryFormat)
}

// applyMacDefaultWallpaper seeds darwin's WallpaperAgent store with the built-in static
// Sonoma Horizon HEIC image once per root so login avoids software-decoding the default
// 4K 10-bit HEVC Aerial video (which stalls wallpaper rendering and burns CPU). Any
// wallpaper already chosen by the user is preserved, and the version stamp guarantees
// later user changes are never overwritten.
func applyMacDefaultWallpaper(root string) error {
	oldMask := syscall.Umask(0)
	defer syscall.Umask(oldMask)

	stampPath := filepath.Join(root, macWallpaperDefaultStamp)
	if b, err := os.ReadFile(stampPath); err == nil && string(b) == macWallpaperDefaultVersion {
		return nil
	}
	if _, err := os.Stat(filepath.Join(root, macDefaultWallpaperRelPath)); err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	if info, err := os.Stat(filepath.Join(root, "Users", macDefaultUser)); err != nil || !info.IsDir() {
		if err != nil && !os.IsNotExist(err) {
			return err
		}
		return nil
	}

	indexPath := filepath.Join(root, macWallpaperStoreRelPath)
	writeStatic := false
	raw, err := os.ReadFile(indexPath)
	if err != nil {
		if !os.IsNotExist(err) {
			return err
		}
		writeStatic = true
	} else if macWallpaperStoreIsSystemDefault(raw) {
		writeStatic = true
	}

	if writeStatic {
		appSupport := filepath.Join(root, "Users", macDefaultUser, "Library/Application Support/com.apple.wallpaper")
		if err := os.MkdirAll(appSupport, 0o755); err != nil {
			return err
		}
		storeDir := filepath.Join(appSupport, "Store")
		if err := os.MkdirAll(storeDir, 0o700); err != nil {
			return err
		}
		b, err := marshalMacStaticWallpaperIndex()
		if err != nil {
			return err
		}
		if err := writeFileAtomicMode(indexPath, b, 0o600); err != nil {
			return err
		}
	}

	if err := os.MkdirAll(filepath.Dir(stampPath), 0o755); err != nil {
		return err
	}
	return writeFileAtomicMode(stampPath, []byte(macWallpaperDefaultVersion), 0o644)
}

// refreshMacDefaultWallpaper upgrades an existing macOS root's default Aerial wallpaper
// to the static Sonoma Horizon picture once while preserving any user-chosen wallpaper.
func refreshMacDefaultWallpaper(root string) error {
	if !isMac(root) {
		return nil
	}
	return applyMacDefaultWallpaper(root)
}

// The Apps launcher asks Spotlight to show its application browser. This
// release disables the Spotlight agent when Campo is enabled, but we prune
// com.apple.campo. Keep the other feature flags and existing Dock layout.
func enableMacApps(root string) error {
	path := filepath.Join(root, "Library/Preferences/FeatureFlags/Domain/IntelligenceFlow.plist")
	flags := map[string]any{}
	raw, err := os.ReadFile(path)
	if err == nil {
		if _, err := plist.Unmarshal(raw, &flags); err != nil {
			return err
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	campo, _ := flags["Campo"].(map[string]any)
	if campo == nil {
		campo = map[string]any{}
	}
	if campo["Enabled"] == false {
		return nil
	}
	campo["Enabled"] = false
	flags["Campo"] = campo
	data, err := plist.Marshal(flags, plist.XMLFormat)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	return writeFileAtomic(path, data)
}

// ensureMacFramebufferPrefs sets hardware cursor + 8-bit BGRA framebuffer keys without
// discarding unrelated preferences already present in each dictionary.
func ensureMacFramebufferPrefs(root string) error {
	for _, p := range []string{
		"Library/Preferences/.GlobalPreferences.plist",
		"private/var/empty/Library/Preferences/.GlobalPreferences.plist",
		"Library/Preferences/com.apple.windowserver.plist",
	} {
		dst := filepath.Join(root, p)
		if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
			return err
		}
		dict := map[string]any{}
		raw, err := os.ReadFile(dst)
		if err != nil {
			if !os.IsNotExist(err) {
				return fmt.Errorf("read %s: %w", p, err)
			}
		} else {
			var existing map[string]any
			if _, err := plist.Unmarshal(raw, &existing); err != nil {
				return fmt.Errorf("decode %s: %w", p, err)
			}
			if existing != nil {
				dict = existing
			}
		}
		dict["CAUseSWCursor"] = false
		dict["CAEnableDeepFramebuffer"] = false
		dict["CADeviceUseCIF10"] = false
		b, err := plist.Marshal(dict, plist.BinaryFormat)
		if err != nil {
			return err
		}
		if err := writeFileAtomic(dst, b); err != nil {
			return err
		}
		_ = os.Chmod(dst, 0o644)
	}
	return nil
}

// macIdentityPanel reads the panel geometry from the root's identity file.
func macIdentityPanel(root string) (w, h, ppi uint32) {
	b, err := os.ReadFile(filepath.Join(root, "System/Library/Caches/idroid/identity"))
	if err != nil {
		return 0, 0, 0
	}
	for _, line := range strings.Split(string(b), "\n") {
		kv := strings.SplitN(strings.TrimSpace(line), "=", 2)
		if len(kv) != 2 {
			continue
		}
		v, _ := strconv.ParseUint(strings.TrimSpace(kv[1]), 10, 32)
		switch kv[0] {
		case "panel_width":
			w = uint32(v)
		case "panel_height":
			h = uint32(v)
		case "panel_ppi":
			ppi = uint32(v)
		}
	}
	return w, h, ppi
}

// macDisplayPanel returns the built-in panel the app boots macOS with: the mac-panel file
// beside the root (written by Kernel.java or BootStats.resolvePanelSpec: "WxH@PPI"), else
// the root's identity file, else MacBookAir10,1's own 2560x1600@227 panel (the identity
// fwprep writes for it).
func macDisplayPanel(root string) (w, h, ppi uint32) {
	const defaultPPI = 227
	clean := filepath.Clean(root)
	iw, ih, ip := macIdentityPanel(clean)
	if b, err := os.ReadFile(filepath.Join(filepath.Dir(clean), "mac-panel")); err == nil {
		var pw, ph, p uint32
		n, _ := fmt.Sscanf(strings.TrimSpace(string(b)), "%dx%d@%d", &pw, &ph, &p)
		if n >= 2 && pw >= 320 && ph >= 320 {
			if n >= 3 && p >= 120 && p <= 1000 {
				return pw, ph, p
			}
			// A mac-panel without a valid PPI keeps the identity's PPI, like ikernel --panel.
			if ip >= 120 && ip <= 1000 {
				return pw, ph, ip
			}
			return pw, ph, defaultPPI
		}
	}
	if iw >= 320 && ih >= 320 {
		if ip < 120 || ip > 1000 {
			ip = defaultPPI
		}
		return iw, ih, ip
	}
	return 2560, 1600, defaultPPI
}

// macTargetDefaultPPMM returns target-default-ppmm for a panel with the given PPI.
// CoreDisplay picks as the default the mode whose logical width is closest to
// target-default-ppmm / 2 points per millimetre across the panel's physical width
// (GetDisplayArea). Pointing that target at the intended startup mode keeps the startup
// default intact now that the scale-resolutions entries add 1.0x modes alongside the
// native mode and its half-size 2.0x mode: native 1.0x on lower-density panels
// (< 190 ppi, e.g. 1920x1080@160, 1440x900@144) and half-size 2.0x on higher-density
// panels (e.g. 2560x1440@220, 2560x1600@227, 2560x1920@440). A fixed 10.0 targets
// 1524 pt on 1920x1080@160, where the new 1600x900 @ 1.0x entry is closer than native
// 1920x1080 and the desktop starts upscaled and blurry.
func macTargetDefaultPPMM(ppi uint32) float64 {
	if ppi < 120 || ppi > 1000 {
		ppi = 227
	}
	ppmm := float64(ppi) / 25.4
	if ppi < 190 {
		ppmm *= 2 // native 1.0x logical width equals the panel width in pixels
	}
	return math.Round(ppmm*100) / 100
}

// macScaleResolutions lists the backing (pixel) sizes for a panel's display override:
// the panel's own pixel size down through smaller same-shape sizes, including the
// half-size HiDPI mode and larger-text modes down to 1280x720 (the smallest source size
// WindowServer keeps). WindowServer's mode list (GenerateModeListForDisplay) reads
// scale-resolutions entries of 12 bytes, big-endian (width, height, 1): each accepted
// backing adds both a 1.0x mode of that pixel size and its 2.0x HiDPI mode at half the
// logical size. Entries wider or taller than the panel's native timing (or under
// 1280x720) are dropped, so the list is tailored to the panel actually booted.
func macScaleResolutions(w, h uint32) [][2]uint32 {
	if w < h {
		// Portrait panel: lay the same shapes out in its orientation.
		var out [][2]uint32
		for _, r := range macScaleResolutions(h, w) {
			out = append(out, [2]uint32{r[1], r[0]})
		}
		return out
	}
	sameShape := func(sw, sh uint32) bool {
		d := int64(w)*int64(sh) - int64(h)*int64(sw)
		if d < 0 {
			d = -d
		}
		return d*1000 <= 12*int64(h)*int64(sw) // within 1.2% of the aspect ratio
	}
	var candidates [][2]uint32
	switch {
	case sameShape(4, 3):
		candidates = [][2]uint32{
			{2560, 1920}, {2400, 1800}, {2304, 1728}, {2240, 1680}, {2048, 1536},
			{1920, 1440}, {1600, 1200}, {1440, 1080}, {1280, 960},
		}
	case sameShape(16, 10):
		candidates = [][2]uint32{
			{3840, 2400}, {3200, 2000}, {2880, 1800}, {2560, 1600}, {2400, 1500}, {2240, 1400},
			{2048, 1280}, {1920, 1200}, {1680, 1050}, {1600, 1000}, {1440, 900}, {1280, 800},
		}
	case sameShape(16, 9):
		candidates = [][2]uint32{
			{3840, 2160}, {3200, 1800}, {2880, 1620}, {2560, 1440}, {2400, 1350},
			{2048, 1152}, {1920, 1080}, {1600, 900}, {1440, 810}, {1280, 720},
		}
	case sameShape(3, 2):
		candidates = [][2]uint32{
			{3000, 2000}, {2700, 1800}, {2400, 1600}, {2256, 1504}, {2160, 1440},
			{1920, 1280}, {1800, 1200}, {1680, 1120}, {1536, 1024}, {1440, 960},
		}
	case sameShape(5, 4):
		candidates = [][2]uint32{{2560, 2048}, {2400, 1920}, {1920, 1536}, {1600, 1280}, {1280, 1024}}
	default:
		// Other panels (ultrawide, MacBook Air 13.6", tall phone panels, ...): fractions of
		// the panel's native pixels, rounded to even sizes so each 2.0x logical size is a
		// whole number.
		evenRound := func(v, mul, div uint32) uint32 {
			n := (uint64(v)*uint64(mul) + uint64(div)/2) / uint64(div)
			return uint32(n) &^ 1
		}
		factors := [][2]uint32{{1, 1}, {15, 16}, {7, 8}, {4, 5}, {3, 4}, {5, 8}, {9, 16}, {1, 2}}
		if w*10 >= h*19 { // 19:9 and taller (phones)
			factors = [][2]uint32{{1, 1}, {8, 9}, {4, 5}, {3, 4}, {2, 3}}
		}
		for _, f := range factors {
			candidates = append(candidates, [2]uint32{evenRound(w, f[0], f[1]), evenRound(h, f[0], f[1])})
		}
	}
	seen := map[[2]uint32]bool{}
	out := make([][2]uint32, 0, len(candidates))
	for _, r := range candidates {
		if r[0] > w || r[1] > h || r[0] < 1280 || r[1] < 720 || r[0]%2 != 0 || r[1]%2 != 0 || seen[r] {
			continue
		}
		if !sameShape(r[0], r[1]) {
			continue
		}
		seen[r] = true
		out = append(out, r)
	}
	sort.Slice(out, func(i, j int) bool {
		if out[i][0] != out[j][0] {
			return out[i][0] > out[j][0]
		}
		return out[i][1] > out[j][1]
	})
	return out
}

// ensureMacDisplayOverride writes a display override plist matching IOMobileFramebufferShim's
// Apple display ID (0x0610 / 0xA045) so CoreDisplay exposes 2.0x HiDPI modes and additional
// resolutions for the panel the app actually boots, instead of only the native timing and
// its half-size 2.0x mode.
//
// CoreDisplay picks as the default the mode whose logical width is closest to
// target-default-ppmm / 2 points per millimetre across the panel's physical width
// (GetDisplayArea), and for this Apple panel it offers the half-size 2.0x mode
// (960x540 on 1920x1080) even with no scale-resolutions at all. With additional
// scale-resolutions entries each also adding a 1.0x mode, a fixed target of 10.0 now
// makes 1600x900 @ 1.0x the closest mode on 1920x1080@160 (1524 pt), replacing native
// 1920x1080. target-default-ppmm is therefore derived from the panel PPI
// (macTargetDefaultPPMM) so the mode that was the startup default before these entries
// stays closest: native 1.0x on lower-density panels (< 190 ppi) and half-size 2.0x on
// higher-density panels.
//
// scale-resolutions entries are 12 bytes: big-endian width, height, and 0x00000001. With
// WindowServer's Apple Silicon mode list each such entry is a source timing that becomes
// both a 1.0x mode and a 2.0x HiDPI mode (half the logical size, the entry's pixels as
// backing store). 16-byte entries (width, height, 1, 0x00200000) carry the mirror-only
// 0x00200000 mode flag and are left out by CoreGraphics and System Settings; 8-byte entries
// are not turned into modes by this mode list at all. WindowServer keeps source timings
// only up to the panel's native pixel size and at least 1280x720, and without the
// framebuffer's IOMFBMaxSrcPixels property (kernel/iokit.cpp sync_display_timing) it clamps
// them further to 1920x1200. Hence the list follows the booted panel's geometry and aspect.
func ensureMacDisplayOverride(root string) error {
	oldMask := syscall.Umask(0)
	defer syscall.Umask(oldMask)

	pw, ph, ppi := macDisplayPanel(root)
	resolutions := macScaleResolutions(pw, ph)
	if len(resolutions) == 0 {
		resolutions = [][2]uint32{{pw, ph}}
	}
	scales := make([][]byte, 0, len(resolutions))
	for _, r := range resolutions {
		var entry [12]byte
		binary.BigEndian.PutUint32(entry[0:4], r[0])
		binary.BigEndian.PutUint32(entry[4:8], r[1])
		binary.BigEndian.PutUint32(entry[8:12], 1)
		scales = append(scales, entry[:])
	}

	doc := map[string]any{
		"DisplayVendorID":             uint64(0x0610),
		"DisplayProductID":            uint64(0xA045),
		"DisplayProductName":          "Color LCD",
		"IOGFlags":                    uint64(4),
		"target-default-ppmm":         macTargetDefaultPPMM(ppi),
		"display-refresh-rate-policy": []byte{0, 0, 0, 0, 0, 0, 0, 1},
		"scale-resolutions":           scales,
	}
	want, err := plist.Marshal(doc, plist.XMLFormat)
	if err != nil {
		return err
	}

	dst := filepath.Join(root, "Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-a045")
	if cur, err := os.ReadFile(dst); err == nil && bytes.Equal(cur, want) {
		return nil
	}
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	if err := writeFileAtomic(dst, want); err != nil {
		return err
	}
	return os.Chmod(dst, 0o644)
}

// sealMacSystemFiles strips write bits from regular files on the sealed System volume
// (/System outside /System/Volumes/Data, /usr, /bin, /sbin) so the host OS itself enforces
// read-only backing files alongside ikernel's EROFS checks (directories keep 0755 so the
// app can cleanly reinstall or uninstall).
func sealMacSystemFiles(root string) error {
	dataPrefix := filepath.Join(root, "System/Volumes/Data")
	for _, top := range []string{"System", "usr", "bin", "sbin"} {
		base := filepath.Join(root, top)
		if _, err := os.Lstat(base); err != nil {
			continue
		}
		err := filepath.WalkDir(base, func(p string, d os.DirEntry, err error) error {
			if err != nil {
				return nil
			}
			if p == dataPrefix {
				return filepath.SkipDir
			}
			if d.Type().IsRegular() {
				if info, ierr := d.Info(); ierr == nil {
					full := info.Mode()
					if perm := full.Perm(); perm&0o222 != 0 {
						sealed := perm &^ os.FileMode(0o222)
						sealed |= full & (os.ModeSetuid | os.ModeSetgid | os.ModeSticky)
						_ = os.Chmod(p, sealed)
					}
				}
			}
			return nil
		})
		if err != nil {
			return err
		}
	}
	return nil
}

// SecurityAgent prefers DefaultDesktop.heic over DefaultBackground.jpg. Decoding
// the stock aerial can block in VideoToolbox XPC while ImageIO holds a lock
// needed for the first login frame. Keep both images and set aside only the
// stock selector when the firmware also supplies the matching JPEG.
func preferMacLoginJPEG(root string) error {
	const aerial = "/System/Library/Wallpapers/.default/DefaultAerial"
	dir := filepath.Join(root, "System/Library/CoreServices")
	heic := filepath.Join(dir, "DefaultDesktop.heic")
	if target, _ := os.Readlink(heic); target != aerial+".heic" {
		return nil
	}
	if target, _ := os.Readlink(filepath.Join(dir, "DefaultBackground.jpg")); target != aerial+".jpg" {
		return nil
	}
	if st, err := os.Lstat(filepath.Join(root, aerial+".jpg")); err != nil || !st.Mode().IsRegular() || st.Size() == 0 {
		return nil
	}
	backup := heic + ".idroid-original"
	if _, err := os.Lstat(backup); !os.IsNotExist(err) {
		return err
	}
	return os.Rename(heic, backup)
}

// prepareMacOSData initializes a macOS root extracted from an IPSW so it boots directly to the
// macOS LoginWindow and Aqua desktop for user "darwin" (password "darwin").
func prepareMacOSData(root string) error {
	// Android app processes inherit umask 0077 from Zygote; clear it while creating guest
	// directories and files so non-root macOS daemons and user "darwin" can traverse them.
	oldMask := syscall.Umask(0)
	defer syscall.Umask(oldMask)

	// 1. Seed Data volume templates (/Applications, /private, /Library, /Users) from SSV.
	tmpl := filepath.Join(root, "System/Library/Templates/Data")
	for _, sub := range []string{"Applications", "private", "Library", "Users"} {
		src := filepath.Join(tmpl, sub)
		if info, err := os.Stat(src); err == nil && info.IsDir() {
			if err := copyTreeIfMissing(src, filepath.Join(root, sub)); err != nil {
				return fmt.Errorf("seed template %s: %w", sub, err)
			}
		}
	}

	// 2. Directory layout, sticky tmp permissions, and firmlink symlinks.
	dirs := []string{
		".resolve",
		"System/Volumes/Data",
		"System/Volumes/Preboot/Cryptexes/OS",
		"System/Volumes/Preboot/Cryptexes/App",
		"System/Volumes/VM",
		"System/Library/Caches/idroid",
		"System/Library/LaunchAgents",
		"private/tmp",
		"private/var/tmp",
		"private/var/run",
		"private/var/log",
		"private/var/folders",
		"private/var/db/timezone",
		"private/var/db/com.apple.xpc.launchd",
		"private/var/db/dslocal/nodes/Default/users",
		"private/var/root/Library/Preferences",
		"private/var/root/Library/Caches",
		"private/var/empty/Library/Preferences",
		"Users/darwin/Desktop",
		"Users/darwin/Documents",
		"Users/darwin/Downloads",
		"Users/darwin/Library/Preferences",
		"Users/darwin/Library/Caches",
		"Users/Shared",
		"Library/Keychains",
		"Library/LaunchAgents",
		"Library/LaunchDaemons",
		"Library/Preferences/FeatureFlags/Domain",
		"Volumes",
	}
	for _, d := range dirs {
		if err := os.MkdirAll(filepath.Join(root, d), 0o755); err != nil {
			return err
		}
	}
	if _, err := ensureDeviceIdentity(root); err != nil {
		return fmt.Errorf("device identity: %w", err)
	}
	// launchd refuses plists whose parent hierarchy is group- or world-writable when SIP is engaged,
	// and non-root users need execute permission on Preboot/Cryptexes to launch Safari and WebKit.
	for _, d := range []string{
		"", ".resolve", "System", "System/Library", "System/Library/xpc",
		"System/Volumes", "System/Volumes/Preboot", "System/Volumes/Preboot/Cryptexes",
		"System/Volumes/Preboot/Cryptexes/OS", "System/Volumes/Preboot/Cryptexes/App",
		"Library", "private", "private/var", "private/var/db", "Users",
	} {
		_ = os.Chmod(filepath.Join(root, d), 0o755)
	}
	for _, d := range []string{"private/tmp", "private/var/tmp"} {
		_ = os.Chmod(filepath.Join(root, d), 0o777|os.ModeSticky)
	}
	// APFS Data-volume resolver symlink checked by SetupAssistantFramework when probing
	// /.resolve/33/private/var/db/.AppleSetupDone; without it loginwindow loops SetupAssistant.
	resolve33 := filepath.Join(root, ".resolve/33")
	_ = os.Remove(resolve33)
	if err := os.Symlink("..", resolve33); err != nil {
		return err
	}
	setupDone := filepath.Join(root, "private/var/db/.AppleSetupDone")
	if err := os.WriteFile(setupDone, nil, 0o644); err != nil {
		return err
	}
	_ = os.Chmod(setupDone, 0o644)
	tzDir := filepath.Join(root, "private/var/db/timezone")
	_ = os.Remove(filepath.Join(tzDir, "zoneinfo"))
	_ = os.Symlink("/usr/share/zoneinfo.default", filepath.Join(tzDir, "zoneinfo"))
	tz := filepath.Join(tzDir, "localtime")
	_ = os.Remove(tz)
	_ = os.Symlink("/usr/share/zoneinfo/UTC", tz)

	for _, name := range []string{"Users", "Applications", "Library", "private", "opt"} {
		dst := filepath.Join(root, "System/Volumes/Data", name)
		if _, err := os.Lstat(dst); os.IsNotExist(err) {
			if err := os.Symlink("/"+name, dst); err != nil {
				return err
			}
		}
	}

	// 3. Provision local user "darwin" (UID 501, GID 20, password "darwin").
	passwdPath := filepath.Join(root, "private/etc/passwd")
	passwdBytes, _ := os.ReadFile(passwdPath)
	if !strings.Contains(string(passwdBytes), "\ndarwin:") && !strings.HasPrefix(string(passwdBytes), "darwin:") {
		if len(passwdBytes) > 0 && passwdBytes[len(passwdBytes)-1] != '\n' {
			passwdBytes = append(passwdBytes, '\n')
		}
		passwdBytes = append(passwdBytes, []byte("darwin:*:501:20:Darwin:/Users/darwin:/bin/zsh\n")...)
		if err := os.WriteFile(passwdPath, passwdBytes, 0o644); err != nil {
			return err
		}
	}

	sysKeychain := filepath.Join(root, "Library/Keychains/System.keychain")
	if _, err := os.Stat(sysKeychain); os.IsNotExist(err) {
		rootCerts := filepath.Join(root, "System/Library/Keychains/SystemRootCertificates.keychain")
		if _, err := os.Stat(rootCerts); err == nil {
			_ = copyFile(rootCerts, sysKeychain)
			_ = os.Chmod(sysKeychain, 0o644)
		}
	}

	salt := sha256.Sum256([]byte("idroid-macos-darwin-501"))
	const iterations = 40000
	entropy := pbkdf2SHA512([]byte("darwin"), salt[:], iterations, 128)
	shadowBytes, err := plist.Marshal(map[string]any{
		"SALTED-SHA512-PBKDF2": map[string]any{
			"entropy":    entropy,
			"iterations": iterations,
			"salt":       salt[:],
		},
	}, plist.BinaryFormat)
	if err != nil {
		return err
	}
	accountPolicy := []byte("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n" +
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n" +
		"<plist version=\"1.0\">\n<dict>\n" +
		"\t<key>failedLoginCount</key>\n\t<integer>0</integer>\n" +
		"\t<key>failedLoginTimestamp</key>\n\t<integer>0</integer>\n" +
		"</dict>\n</plist>\n")
	userRec := map[string]any{
		"name":                  []string{macDefaultUser},
		"realname":              []string{"Darwin"},
		"uid":                   []string{"501"},
		"gid":                   []string{"20"},
		"home":                  []string{"/Users/darwin"},
		"shell":                 []string{"/bin/zsh"},
		"passwd":                []string{"********"},
		"hint":                  []string{macPasswordHint},
		"generateduid":          []string{macDarwinGUID},
		"record_daemon_version": []string{"10070000"},
		"authentication_authority": []string{
			";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2,SRP-RFC5054-4096-SHA512-PBKDF2>",
		},
		"ShadowHashData":    [][]byte{shadowBytes},
		"accountPolicyData": [][]byte{accountPolicy},
	}
	darwinPlist := filepath.Join(root, "private/var/db/dslocal/nodes/Default/users/darwin.plist")
	if err := writePlistIfMissing(darwinPlist, userRec); err != nil {
		return err
	}
	_ = os.Chmod(darwinPlist, 0o600)
	if err := ensureMacAdminGroup(root); err != nil {
		return err
	}
	if err := applyMacLoginHint(root); err != nil {
		return err
	}

	// 4. First-login preferences (seeded only when absent so re-running fwprep data preserves
	// user password, login settings, and Dock customizations), plus repeatable system flags.
	prefsDir := filepath.Join(root, "Users/darwin/Library/Preferences")
	lw := map[string]any{
		"SystemVersionStampAsNumber": 453116160,
		"BuildVersionStampAsNumber":  54595680,
		"SystemVersionStampAsString": "27.2.1",
		"BuildVersionStampAsString":  "26B131",
		"MiniBuddyLaunchedForBuild":  "26B131",
	}
	if err := writePlistIfMissing(filepath.Join(prefsDir, "loginwindow.plist"), lw); err != nil {
		return err
	}
	if err := writePlistIfMissing(filepath.Join(prefsDir, "com.apple.loginwindow.plist"), lw); err != nil {
		return err
	}
	sa := map[string]any{
		"DidSeeAccessibility":         true,
		"DidSeeAppearanceSetup":       true,
		"DidSeeApplePaySetup":         true,
		"DidSeeCloudSetup":            true,
		"DidSeeIntelligence":          true,
		"DidSeePrivacy":               true,
		"DidSeeScreenTime":            true,
		"DidSeeSiriSetup":             true,
		"DidSeeTouchIDSetup":          true,
		"LastSeenBuddyBuildVersion":   "26B131",
		"LastSeenCloudProductVersion": "27.2.1",
		"RunNonInteractive":           true,
	}
	if err := writePlistIfMissing(filepath.Join(prefsDir, "com.apple.SetupAssistant.plist"), sa); err != nil {
		return err
	}

	if err := enableMacApps(root); err != nil {
		return err
	}
	dockApps := [][2]string{
		{"Apps", "file:///System/Applications/Apps.app"},
		{"Safari", "file:///Applications/Safari.app"},
		{"Terminal", "file:///System/Applications/Utilities/Terminal.app"},
		{"TextEdit", "file:///System/Applications/TextEdit.app"},
		{"Calculator", "file:///System/Applications/Calculator.app"},
		{"Activity Monitor", "file:///System/Applications/Utilities/Activity%20Monitor.app"},
		{"System Settings", "file:///System/Applications/System%20Settings.app"},
	}
	tiles := make([]any, 0, len(dockApps))
	for i, a := range dockApps {
		tiles = append(tiles, map[string]any{
			"GUID":      1000 + i,
			"tile-type": "file-tile",
			"tile-data": map[string]any{
				"file-label": a[0],
				"file-type":  41,
				"file-data":  map[string]any{"_CFURLString": a[1], "_CFURLStringType": 15},
			},
		})
	}
	dock := map[string]any{
		"version":           1,
		"mod-count":         2,
		"loc":               "en_US:US",
		"region":            "US",
		"tilesize":          64,
		"show-recents":      false,
		"persistent-apps":   tiles,
		"persistent-others": []any{},
	}
	dockPlist := filepath.Join(prefsDir, "com.apple.dock.plist")
	if err := writePlistIfMissing(dockPlist, dock); err != nil {
		return err
	}
	_ = os.Chmod(dockPlist, 0o600)

	// Reduce Transparency, as Accessibility > Display writes it. WindowServer's blurs behind
	// the menu bar, the Dock, sidebars and menus cost it several render passes each through
	// metal2vulkan: on a Galaxy Z Fold 7 (Adreno 830) turning it on brought the swap-to-picture
	// median from 20-40 ms to 3-6 ms and the frames shown from 12-30 to 40-50 a second. Only
	// a new user's default: System Settings turns it off again.
	for name, v := range map[string]map[string]any{
		"com.apple.universalaccess.plist": {"reduceTransparency": true},
		"com.apple.Accessibility.plist":   {"EnhancedBackgroundContrastEnabled": 1},
	} {
		p := filepath.Join(prefsDir, name)
		if err := writePlistIfMissing(p, v); err != nil {
			return err
		}
		_ = os.Chmod(p, 0o600)
	}

	ffDir := filepath.Join(root, "Library/Preferences/FeatureFlags/Domain")
	if err := writeXMLPlist(filepath.Join(ffDir, "IconServices.plist"), map[string]any{
		"EnhancedGlass":           map[string]any{"Enabled": false},
		"debug_placeholder_icons": map[string]any{"Enabled": false},
		"interior_debug_content":  map[string]any{"Enabled": false},
	}); err != nil {
		return err
	}
	if err := writeXMLPlist(filepath.Join(ffDir, "NeptuneWallpaper.plist"), map[string]any{
		"one": map[string]any{"Enabled": false},
	}); err != nil {
		return err
	}

	// Software cursor + 8-bit BGRA framebuffer: without CAEnableDeepFramebuffer=false and
	// CADeviceUseCIF10=false, macOS WindowServer composites into 2-plane 10-bit 'b3a8',
	// which ikernel's single-plane framebuffer presenter rejects.
	if err := ensureMacFramebufferPrefs(root); err != nil {
		return err
	}
	if err := ensureMacDisplayOverride(root); err != nil {
		return err
	}
	if err := applyMacDefaultWallpaper(root); err != nil {
		return err
	}

	if err := preferMacLoginJPEG(root); err != nil {
		return err
	}

	// 5. Desktop volume icon.
	icnsSrc := filepath.Join(root, "System/Library/Extensions/IOStorageFamily.kext/Contents/Resources/Internal.icns")
	if _, err := os.Stat(icnsSrc); err == nil {
		for _, dst := range []string{"System/Volumes/Data/.VolumeIcon.icns", ".VolumeIcon.icns"} {
			_ = copyFile(icnsSrc, filepath.Join(root, dst))
			_ = os.Chmod(filepath.Join(root, dst), 0o644)
		}
	}

	// Remove postfixsetup shell script job from the Data volume template (not needed in guest).
	_ = os.Remove(filepath.Join(root, "Library/LaunchDaemons/com.apple.postfixsetup.plist"))

	// 6. Prune unavailable hardware/cloud Apple daemons and user LaunchAgents offline,
	// and seal System backing files.
	if err := applyMacLaunchdPruning(root); err != nil {
		return err
	}
	return sealMacSystemFiles(root)
}

// repairMacOSData upgrades an existing macOS root prepared by an older fwprep in place
// (restoring Data directory permissions clobbered by Android's umask 0077, ensuring
// /.resolve/33, writing shallow-framebuffer preferences, and pruning LaunchAgents).
func repairMacOSData(root string) error {
	oldMask := syscall.Umask(0)
	defer syscall.Umask(oldMask)

	tmpl := filepath.Join(root, "System/Library/Templates/Data")
	for _, sub := range []string{"private", "Library", "Users"} {
		src := filepath.Join(tmpl, sub)
		if info, err := os.Stat(src); err == nil && info.IsDir() {
			_ = filepath.WalkDir(src, func(p string, d os.DirEntry, err error) error {
				if err != nil || !d.IsDir() {
					return nil
				}
				rel, err := filepath.Rel(src, p)
				if err != nil {
					return nil
				}
				dst := filepath.Join(root, sub, rel)
				if st, serr := os.Stat(dst); serr == nil && st.IsDir() {
					if tinfo, terr := os.Lstat(p); terr == nil {
						_ = os.Chmod(dst, tinfo.Mode().Perm()|0o700)
					}
				}
				return nil
			})
		}
	}

	for _, d := range []string{
		".resolve", "private", "private/etc", "private/var", "private/var/db",
		"private/var/db/timezone", "private/var/run", "private/var/folders",
		"private/var/empty", "private/var/empty/Library", "private/var/empty/Library/Preferences",
		"private/var/log", "private/var/db/com.apple.xpc.launchd",
		"Library", "Library/Keychains", "Library/LaunchAgents", "Library/LaunchDaemons",
		"Library/Preferences", "Library/Preferences/FeatureFlags", "Library/Preferences/FeatureFlags/Domain",
		"Library/Application Support",
		"Users", "Users/Shared", "Users/darwin", "Users/darwin/Desktop", "Users/darwin/Documents",
		"Users/darwin/Downloads", "Users/darwin/Library", "Users/darwin/Library/Preferences",
		"Users/darwin/Library/Caches",
	} {
		p := filepath.Join(root, d)
		if err := os.MkdirAll(p, 0o755); err == nil {
			_ = os.Chmod(p, 0o755)
		}
	}
	for _, d := range []string{"private/tmp", "private/var/tmp"} {
		_ = os.Chmod(filepath.Join(root, d), 0o777|os.ModeSticky)
	}
	resolve33 := filepath.Join(root, ".resolve/33")
	_ = os.Remove(resolve33)
	if err := os.Symlink("..", resolve33); err != nil {
		return err
	}
	tzZoneinfo := filepath.Join(root, "private/var/db/timezone/zoneinfo")
	if _, err := os.Lstat(tzZoneinfo); os.IsNotExist(err) {
		_ = os.Symlink("/usr/share/zoneinfo.default", tzZoneinfo)
	}
	setupDone := filepath.Join(root, "private/var/db/.AppleSetupDone")
	if _, err := os.Stat(setupDone); os.IsNotExist(err) {
		_ = os.WriteFile(setupDone, nil, 0o644)
	}
	_ = os.Chmod(setupDone, 0o644)

	if err := ensureMacFramebufferPrefs(root); err != nil {
		return err
	}
	if err := ensureMacDisplayOverride(root); err != nil {
		return err
	}
	if err := applyMacDefaultWallpaper(root); err != nil {
		return err
	}
	for _, p := range []string{
		"Library/Preferences/FeatureFlags/Domain/MenuBar.plist",
		"Library/Preferences/FeatureFlags/Domain/IconServices.plist",
		"Library/Preferences/FeatureFlags/Domain/NeptuneWallpaper.plist",
		"Users/darwin/Library/Preferences/loginwindow.plist",
		"Users/darwin/Library/Preferences/com.apple.loginwindow.plist",
		"Users/darwin/Library/Preferences/com.apple.SetupAssistant.plist",
	} {
		_ = os.Chmod(filepath.Join(root, p), 0o644)
	}
	_ = os.Chmod(filepath.Join(root, "private/var/db/dslocal/nodes/Default/users/darwin.plist"), 0o600)
	if err := ensureMacAdminGroup(root); err != nil {
		return err
	}
	_ = os.Chmod(filepath.Join(root, "Users/darwin/Library/Preferences/com.apple.dock.plist"), 0o600)

	_ = os.Remove(filepath.Join(root, "Library/LaunchDaemons/com.apple.postfixsetup.plist"))

	if _, err := os.Stat(filepath.Join(root, "System/Library/xpc/launchd.plist")); err == nil {
		if err := applyMacLaunchdPruning(root); err != nil {
			return err
		}
	}
	return nil
}
