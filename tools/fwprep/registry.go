// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"flag"
	"fmt"
	"hash/fnv"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/blacktop/lzfse-cgo"
)

// The IOKit registry ikernel serves (System/Library/Caches/idroid/registry.bin): the
// device's own DeviceTree, as iBoot hands it to XNU with placeholders filled in, in the
// IODeviceTree plane, and the IOService plane's services the system looks up (AMFI,
// IOResources, power, storage, input, the display). ikernel reads it (kernel/iokit.cpp).
//
// Output: OSSerializeBinary of a node tree; each node is a dictionary
//   {"name", "class", "chain" (classes, most derived first), "id",
//    "planes" (1 IOService, 2 IODeviceTree), "props", "children"}

// ---- values: what OSSerializeBinary has, in an order that is kept ----

type kv struct {
	k string
	v value
}

type value interface{}

type (
	vStr   string
	vData  []byte
	vNum   uint64 // 64-bit
	vU32   uint64 // 32-bit
	vBool  bool
	vArray []value
	vDict  []kv
)

func (d vDict) get(k string) (value, int) {
	for i, e := range d {
		if e.k == k {
			return e.v, i
		}
	}
	return nil, -1
}

// set replaces a key where it is (as a Python dict does) or appends it.
func (d *vDict) set(k string, v value) {
	if _, i := d.get(k); i >= 0 {
		(*d)[i].v = v
		return
	}
	*d = append(*d, kv{k, v})
}

func (d *vDict) del(k string) {
	if _, i := d.get(k); i >= 0 {
		*d = append((*d)[:i], (*d)[i+1:]...)
	}
}

// ---- the DeviceTree (flattened, as in XNU's pexpert/DeviceTree) ----

type dtProp struct {
	name        string
	value       []byte
	placeholder bool
}

type dtNode struct {
	props    []dtProp
	children []*dtNode
}

func (n *dtNode) prop(name string) ([]byte, bool) {
	for _, p := range n.props {
		if p.name == name {
			return p.value, true
		}
	}
	return nil, false
}

func parseDT(b []byte) (*dtNode, error) {
	var node func(off int) (*dtNode, int, error)
	node = func(off int) (*dtNode, int, error) {
		if off+8 > len(b) {
			return nil, 0, fmt.Errorf("short device tree")
		}
		nprops, nchildren := int(le.Uint32(b[off:])), int(le.Uint32(b[off+4:]))
		off += 8
		n := &dtNode{}
		for i := 0; i < nprops; i++ {
			if off+36 > len(b) {
				return nil, 0, fmt.Errorf("short device tree")
			}
			name := string(bytes.SplitN(b[off:off+32], []byte{0}, 2)[0])
			length := le.Uint32(b[off+32:])
			placeholder := length&0x80000000 != 0
			length &= 0x7FFFFFFF
			if off+36+int(length) > len(b) {
				return nil, 0, fmt.Errorf("short device tree")
			}
			n.props = append(n.props, dtProp{name, b[off+36 : off+36+int(length)], placeholder})
			off += 36 + int((length+3)&^3)
		}
		for i := 0; i < nchildren; i++ {
			c, next, err := node(off)
			if err != nil {
				return nil, 0, err
			}
			n.children = append(n.children, c)
			off = next
		}
		return n, off, nil
	}
	n, _, err := node(0)
	return n, err
}

// im4pPayload is the payload of an IM4P (DER), LZFSE-decompressed where it is compressed.
func im4pPayload(b []byte) ([]byte, error) {
	// SEQUENCE { IA5String "IM4P", IA5String type, IA5String description, OCTET STRING
	// payload, [SEQUENCE { INTEGER algorithm, INTEGER size }] }
	header := func(p int) (tag byte, start, end int, err error) {
		if p+2 > len(b) {
			return 0, 0, 0, fmt.Errorf("short IM4P")
		}
		tag = b[p]
		l := int(b[p+1])
		start = p + 2
		if l&0x80 != 0 {
			n := l & 0x7F
			if n > 4 || start+n > len(b) {
				return 0, 0, 0, fmt.Errorf("bad IM4P length")
			}
			l = 0
			for i := 0; i < n; i++ {
				l = l<<8 | int(b[start+i])
			}
			start += n
		}
		if start+l > len(b) {
			return 0, 0, 0, fmt.Errorf("short IM4P")
		}
		return tag, start, start + l, nil
	}
	tag, p, end, err := header(0)
	if err != nil || tag != 0x30 {
		return nil, fmt.Errorf("not an IM4P")
	}
	var fields [][]byte
	var tags []byte
	for p < end {
		t, s, e, err := header(p)
		if err != nil {
			return nil, err
		}
		fields, tags = append(fields, b[s:e]), append(tags, t)
		p = e
	}
	if len(fields) < 4 || string(fields[0]) != "IM4P" || tags[3] != 0x04 {
		return nil, fmt.Errorf("not an IM4P")
	}
	payload := fields[3]
	if bytes.HasPrefix(payload, []byte("bvx")) {
		out := lzfse.DecodeBuffer(payload)
		if len(out) == 0 {
			return nil, fmt.Errorf("cannot decompress the IM4P payload")
		}
		return out, nil
	}
	return payload, nil
}

// ---- the registry ----

type regNode struct {
	name, class string
	chain       []string
	planes      uint64
	props       vDict
	id          uint64
	children    []*regNode
}

// Values iBoot would fill in from syscfg; anything else left as a placeholder is dropped.
var fills = map[string][]byte{
	"serial-number":           []byte("F2LXJ0NN0D27\x00"),
	"mlb-serial-number":       []byte("C07D27000000000AB\x00"),
	"region-info":             []byte("CH/A\x00"),
	"model-number":            []byte("MPUX3\x00"),
	"regulatory-model-number": []byte("A2649\x00"),
	"config-number":           make([]byte, 16),
	"unique-chip-id":          u64(0x001A2B3C4D5E6F70),
	"chip-id":                 u32(0x8110),
	"board-id":                u32(0x0E),
	"mac-address-wifi0":       {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x01},
	"mac-address-bluetooth0":  {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x02},
	"mac-address-ethernet0":   {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x03},
	"local-mac-address":       {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x01},
}

// Properties XNU adds to device tree nodes at boot.
var added = map[string][]kv{
	"sep": {{"sepfw-loaded", vData(u32(1))}},
	"chosen": {
		// iBoot writes the panel's UI scale here (3: @3x, 390 x 844 points on this panel);
		// MobileGestalt's main-screen-scale and with it every UIKit size come from it.
		{"display-scale", vData(u32(3))},
	},
}

// The phone's alone, set by buildRegistry for the phone's tree.
var phoneAdded = map[string][]kv{
	"chosen": {
		// The fuse state iBoot reports. The template has zeros; this is a production-fused
		// device that has been demoted (certificate production/secure, effective AP
		// production status 0). It is the closest real state to this environment, where
		// nothing enforces the secure boot chain, and it is the one in which the firmware
		// itself skips activation (mobileactivationd "hactivates"): there is no SEP identity
		// or baseband to activate, and without it SpringBoard treats the device as bricked
		// and stays in Setup.
		{"certificate-production-status", vData(u32(1))},
		{"certificate-security-mode", vData(u32(1))},
		{"effective-production-status-ap", vData(u32(0))},
		{"effective-production-status-sep", vData(u32(1))},
		{"effective-security-mode-ap", vData(u32(1))},
		{"effective-security-mode-sep", vData(u32(1))},
	},
}

// What differs on a watch (Watch7,1: S9, board 8): the chip, and a panel at @2x. Set by
// buildRegistry for the tree it is given. The watch's tree keeps the fuse state its template has:
// the phone's stands in for an activation a phone needs before SpringBoard shows its Home Screen,
// and nothing of a watch's boot here was found to need one (its setup is pairing, which the
// firmware's own ForceNoBuddy leaves out: data.go).
var watchFills = map[string][]byte{
	"chip-id":                 u32(0x8310),
	"board-id":                u32(0x08),
	"regulatory-model-number": []byte("A2978\x00"),
}
var watchAdded = map[string][]kv{
	"chosen": {{"display-scale", vData(u32(2))}},
}

// What differs on an iPad (iPad14,1, the iPad mini of the 6th generation, Wi-Fi: the phone's
// chip on board 4): what iBoot would fill in of its own, and a panel at @2x. Its fuse state
// is the phone's, for the phone's reason: it has SpringBoard, and an activation to be past.
var padFills = map[string][]byte{
	"serial-number":           []byte("F2LXJ0NN0J31\x00"),
	"mlb-serial-number":       []byte("C07J31000000000AB\x00"),
	"region-info":             []byte("LL/A\x00"),
	"model-number":            []byte("MK7M3\x00"),
	"regulatory-model-number": []byte("A2567\x00"),
	"board-id":                u32(0x04),
}

func padAdded() map[string][]kv {
	chosen := append([]kv{}, phoneAdded["chosen"]...)
	return map[string][]kv{"chosen": append(chosen, kv{"display-scale", vData(u32(2))})}
}

var deviceFills map[string][]byte
var deviceAdded map[string][]kv

// Nodes left out: hardware whose absence the system handles (xART: no gigalocker, no SEP
// object storage).
var removed = map[string]bool{"xART": true}

func u32(v uint32) []byte { return binary.LittleEndian.AppendUint32(nil, v) }
func u64(v uint64) []byte { return binary.LittleEndian.AppendUint64(nil, v) }

func cstr(b []byte) string { return string(bytes.SplitN(b, []byte{0}, 2)[0]) }

var base = []string{"IOService", "IORegistryEntry", "OSObject"}

func cat(a []string, b ...string) []string { return append(append([]string{}, b...), a...) }

type ids struct{ next uint64 }

func (i *ids) take() uint64 { i.next++; return i.next - 1 }

func dtToNodes(n *dtNode, id *ids) *regNode {
	var props vDict
	for _, p := range n.props {
		if p.placeholder {
			if f, ok := deviceFills[p.name]; ok {
				props.set(p.name, vData(f))
			} else if f, ok := fills[p.name]; ok {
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
	for _, e := range added[name] {
		props.set(e.k, e.v)
	}
	for _, e := range deviceAdded[name] {
		props.set(e.k, e.v)
	}
	r := &regNode{name: name, class: "IOService", chain: []string{"IOService", "IORegistryEntry", "OSObject"},
		planes: 2, props: props, id: id.take()}
	for _, c := range n.children {
		v, _ := c.prop("name")
		if removed[cstr(v)] {
			continue
		}
		r.children = append(r.children, dtToNodes(c, id))
	}
	return r
}

func service(name, cls string, chain []string, props vDict, id *ids) *regNode {
	p := vDict{{"IOClass", vStr(cls)}, {"IOProviderClass", vStr("IOResources")},
		{"IOMatchCategory", vStr(cls)}, {"IOUserClientClass", vStr(cls + "UserClient")}}
	for _, e := range props {
		p.set(e.k, e.v)
	}
	return &regNode{name: name, class: cls, chain: cat(chain, cls), planes: 1, props: p, id: id.take()}
}

func strs(s ...string) vArray {
	var a vArray
	for _, x := range s {
		a = append(a, vStr(x))
	}
	return a
}

// volumeUUID stands for a volume's UUID: made from the BSD name, the same every time.
func volumeUUID(bsd string) string {
	h := fnv.New32a()
	h.Write([]byte(bsd))
	return fmt.Sprintf("D27A%08X-0000-4000-8000-000000000001", h.Sum32()%0xFFFFFFFF)
}

func cameraServices(id *ids) []*regNode {
	return []*regNode{
		service("iDroidPreviewScaler", "AppleM2ScalerCSCDriver", base, vDict{
			{"IOSurfaceAcceleratorCapabilitiesDict", vDict{
				{"IOSurfaceAcceleratorFilterHorizontalTapsCount", vNum(2)},
				{"IOSurfaceAcceleratorFilterVerticalTapsCount", vNum(2)},
				{"IOSurfaceAcceleratorFilterHorizontalPhasesCount", vNum(256)},
				{"IOSurfaceAcceleratorFilterVerticalPhasesCount", vNum(256)},
				{"IOSurfaceAcceleratorFilterCoefficientsPrePointBits", vNum(2)},
				{"IOSurfaceAcceleratorFilterCoefficientsPostPointBits", vNum(8)},
				{"IOSurfaceAcceleratorCapabilitiesSymmetricScaling", vBool(false)},
				{"IOSurfaceAcceleratorCapabilitiesMaxHUpscale", vNum(4)},
				{"IOSurfaceAcceleratorCapabilitiesMaxVUpscale", vNum(4)},
				{"IOSurfaceAcceleratorCapabilitiesMaxHDownscale", vNum(4)},
				{"IOSurfaceAcceleratorCapabilitiesMaxVDownscale", vNum(4)},
				{"IOSurfaceAcceleratorCapabilitiesMinSourceWidth", vNum(2)},
				{"IOSurfaceAcceleratorCapabilitiesMinSourceHeight", vNum(2)},
				{"IOSurfaceAcceleratorCapabilitiesMinDestWidth", vNum(2)},
				{"IOSurfaceAcceleratorCapabilitiesMinDestHeight", vNum(2)},
			}},
		}, id),
		service("iDroidCamera", "AppleCamera", base, vDict{{"FirmwareLoaded", vBool(true)}}, id),
	}
}

func buildRegistry(dt *dtNode, camera bool) *regNode {
	return buildRegistryWithIdentity(dt, camera, nil)
}

func buildRegistryWithIdentity(dt *dtNode, camera bool, devID *deviceIdentity) *regNode {
	id := &ids{0x100000100}
	deviceFills, deviceAdded = nil, phoneAdded
	m, _ := dt.prop("model")
	watch := strings.HasPrefix(cstr(m), "Watch")
	if watch {
		deviceFills, deviceAdded = watchFills, watchAdded
	}
	if strings.HasPrefix(cstr(m), "iPad") {
		deviceFills, deviceAdded = padFills, padAdded()
	}
	if devID != nil {
		deviceFills = applyIdentityFills(deviceFills, devID)
	}
	tree := dtToNodes(dt, id)
	// Only services the kernel implements (or that are harmless when present) are published:
	// a published service sends its clients down the hardware path.
	services := []*regNode{
		service("IOResources", "IOResources", base, vDict{{"IOKit", vBool(true)}, {"IOBSD", vBool(true)},
			{"IOConsoleUsers", vBool(true)}}, id),
		service("AppleMobileFileIntegrity", "AppleMobileFileIntegrity", base, nil, id),
		service("IOPMrootDomain", "IOPMrootDomain", base,
			vDict{{"SleepSupported", vBool(false)}, {"System Capabilities", vNum(0x1f)}}, id),
		service("IOCoreSurfaceRoot", "IOSurfaceRoot", base, nil, id), // IOSurface matches it by this name
		service("AppleSEPManager", "AppleSEPManager", base, nil, id),
		service("AppleKeyStore", "AppleKeyStore", base, nil, id),
	}
	if camera {
		services = append(services, cameraServices(id)...)
	}
	services = append(services,
		service("IOKitDiagnostics", "IOKitDiagnostics", base, nil, id),
		service("IOUserServer", "IOUserServer", base, nil, id),
	)
	// Storage: the NVMe-backed APFS container and its volumes, as the boot sees them.
	media := []string{"IOMedia", "IOStorage", "IOService", "IORegistryEntry", "OSObject"}
	const apfsContent = "41504653-0000-11AA-AA11-00306543ECAC"
	roleValues := map[string]uint64{"System": 0x1, "User": 0x2, "Recovery": 0x4, "VM": 0x8, "Preboot": 0x10,
		"Installer": 0x20, "Data": 0x40, "Baseband": 0x80, "Update": 0xC0, "xART": 0x100, "Hardware": 0x140}
	volume := func(bsd, role, name string, writable, sealed bool, snapshot string) *regNode {
		parts := strings.Split(bsd, "s")
		minor, _ := strconv.Atoi(parts[len(parts)-1])
		sealedStr := "No"
		if sealed {
			sealedStr = "Yes"
		}
		props := vDict{{"BSD Name", vStr(bsd)}, {"RoleValue", vNum(roleValues[role])}, {"BSD Major", vNum(1)},
			{"BSD Minor", vNum(uint64(minor + 3))}, {"Role", strs(role)}, {"FullName", vStr(name)},
			{"UUID", vStr(volumeUUID(bsd))}, {"Content", vStr(apfsContent)}, {"Writable", vBool(writable)},
			{"Sealed", vStr(sealedStr)}, {"Whole", vBool(false)}, {"Leaf", vBool(true)}, {"Removable", vBool(false)},
			{"Ejectable", vBool(false)}, {"Encrypted", vBool(!sealed)}, {"Size", vNum(4 << 30)},
			{"Preferred Block Size", vNum(4096)}, {"Open", vBool(true)}, {"Status", vStr("Online")}}
		var kids []*regNode
		if snapshot != "" {
			kids = append(kids, &regNode{name: snapshot, class: "AppleAPFSSnapshot", chain: cat(media, "AppleAPFSSnapshot"),
				planes: 1, id: id.take(), props: vDict{{"BSD Name", vStr(bsd + "s1")}, {"Role", strs(role)},
					{"Content", vStr(apfsContent)}, {"Writable", vBool(false)}}})
		}
		return &regNode{name: name, class: "AppleAPFSVolume", chain: cat(media, "AppleAPFSVolume"), planes: 1,
			id: id.take(), props: props, children: kids}
	}
	container := &regNode{name: "AppleAPFSContainer", class: "AppleAPFSContainer",
		chain:  []string{"AppleAPFSContainer", "IOStorage", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: id.take(),
		props: vDict{{"BSD Name", vStr("disk0s1")}, {"Content", vStr("EF57347C-0000-11AA-AA11-00306543ECAC")},
			{"UUID", vStr("D27A0000-0000-4000-8000-0000000000C0")}}}
	container.children = []*regNode{
		volume("disk0s1s1", "System", "System", false, true, "com.apple.os.update-0000000000000000"),
		volume("disk0s1s2", "Data", "Data", true, false, ""),
		volume("disk0s1s3", "Preboot", "Preboot", true, false, ""),
		volume("disk0s1s4", "VM", "VM", true, false, ""),
		volume("disk0s1s5", "Update", "Update", true, false, ""),
		volume("disk0s1s6", "xART", "xART", true, false, ""),
		volume("disk0s1s7", "Hardware", "Hardware", true, false, ""),
	}
	physical := &regNode{name: "APPLE SSD", class: "IOMedia", chain: media, planes: 1, id: id.take(),
		props: vDict{{"BSD Name", vStr("disk0")}, {"Whole", vBool(true)}, {"Size", vNum(128 << 30)},
			{"BSD Major", vNum(1)}, {"BSD Minor", vNum(0)}, {"Preferred Block Size", vNum(4096)},
			{"Content", vStr("GUID_partition_scheme")}}}
	physical.children = []*regNode{{name: "Container", class: "IOMedia", chain: media, planes: 1, id: id.take(),
		props: vDict{{"BSD Name", vStr("disk0s1")}, {"Content", vStr(strings.Replace(apfsContent, "41504653", "7C3457EF", 1))},
			{"BSD Major", vNum(1)}, {"BSD Minor", vNum(1)}, {"Preferred Block Size", vNum(4096)},
			{"Whole", vBool(false)}, {"Size", vNum(128 << 30)}},
		children: []*regNode{container}}}
	services = append(services, physical)

	// Input. Touch: the panel's sensor as a generic HID digitizer (an IOHIDEventService the
	// HID event system in backboardd opens through IOHIDEventServicePlugin). On the phone
	// the sensor is AppleMultitouchSPI, whose frames a user-space plug-in turns into events
	// with firmware and calibration that are not here; a touch screen that reports
	// finished digitizer events is what the host's touches amount to. Buttons: the side
	// and volume buttons, keys of the consumer page.
	services = append(services, hidService(id, "touchscreen", "Touchscreen", 0x0D, 0x04, vDict{{"DisplayIntegrated", vBool(true)}}))
	services = append(services, hidService(id, "buttons", "Buttons", 0x0C, 0x01, nil))
	// The motion sensors: the phone's (a watch's are not fed by anything yet).
	if !watch {
		services = append(services, stylusService(id))
		services = append(services, motionServices(id)...)
		services = append(services, ringerService(id), keyboardService(id), gamepadService(id), mouseService(id))
	}

	services = append(services, batteryService(id))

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
	// One Data volume holds everything here: without the separate User volume (and the
	// sessions restore binds to it) the tree must not announce the split layout, or
	// usermanagerd refuses to boot with no user sessions.
	if fs := find(tree, "filesystems"); fs != nil {
		fs.props.del("e-apfs")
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
	// No Wi-Fi chip is emulated: with the tree's wlan node launchd loads wifid, which then
	// never gets as far as serving its clients, and they wait for it forever. Without the
	// node the job is not loaded and lookups of its services fail at once.
	drop(tree, "wlan")
	// No modem either: without the baseband node launchd loads CommCenter's non-cellular
	// job and the telephony stack answers as on a Wi-Fi-only device, instead of waiting
	// for a baseband that never boots.
	drop(tree, "baseband")
	// Display: the framebuffer service sits on the DeviceTree's display pipe (disp0), where
	// IOMobileFramebuffer.framework looks for device_type and the panel properties.
	if disp0 := find(tree, "disp0"); disp0 != nil {
		disp0.children = append(disp0.children, &regNode{name: "disp0", class: "IOMobileFramebufferShim",
			chain: append([]string{"IOMobileFramebufferShim", "IOMobileFramebuffer"}, base...), planes: 1, id: id.take(),
			props: vDict{{"IOClass", vStr("IOMobileFramebufferShim")}, {"IOProviderClass", vStr("AppleARMIODevice")},
				{"IOUserClientClass", vStr("IOMobileFramebufferUserClient")}, {"IOMFBDisplayExternal", vBool(false)},
				{"IOMFBNumLayers", framebufferLayers()}}})
	}
	// On the OLED phone the same interface is a virtual control, not a claim
	// about the physical panel. Without it CoreBrightness ignores slider changes.
	if node := find(tree, "backlight"); node != nil && (lcd(dt) || strings.HasPrefix(cstr(m), "iPhone")) {
		node.children = append(node.children, backlightService(node, id))
	}
	// The platform expert is named after the board and carries the device tree root's model
	// and compatible; a tree without them is taken for the phone's.
	model, compatible, board := []byte("iPhone14,7\x00"), []byte("D27AP\x00iPhone14,7\x00AppleARM\x00"), "D27AP"
	if m, ok := dt.prop("model"); ok && len(m) > 1 {
		model = m
	}
	if c, ok := dt.prop("compatible"); ok && len(c) > 1 {
		compatible, board = c, cstr(c)
	}
	platformSerial := cstr(fills["serial-number"])
	if s, ok := deviceFills["serial-number"]; ok {
		platformSerial = cstr(s)
	}
	platformUUID := "6B0E3C9A-1D27-4F2A-9C11-D27A00000001"
	if devID != nil {
		platformSerial = devID.Serial
		platformUUID = devID.UUID
	}
	platform := &regNode{name: board, class: "AppleARMPE",
		chain: []string{"AppleARMPE", "IOPlatformExpert", "IOService", "IORegistryEntry", "OSObject"}, planes: 1, id: id.take(),
		props: vDict{{"IOPlatformSerialNumber", vStr(platformSerial)},
			{"IOPlatformUUID", vStr(platformUUID)},
			{"model", vData(model)}, {"compatible", vData(compatible)},
			{"IOPolledInterface", vStr("")}},
		children: services}
	return &regNode{name: "Root", class: "IORegistryEntry", chain: []string{"IORegistryEntry", "OSObject"}, planes: 3,
		id: 0x100000100 - 1, props: vDict{{"IOKitBuildVersion", vStr("Darwin Kernel Version 27.2.0")},
			{"OSKernelCPUType", vU32(0x0100000C)}, {"OSKernelCPUSubtype", vU32(2)},
			{"IORegistryPlanes", vDict{{"IOService", vStr("IOService")}, {"IODeviceTree", vStr("IODeviceTree")}}}},
		children: []*regNode{platform, tree}}
}

// framebufferLayers is what the framebuffer service says of its planes: one, which takes the
// whole frame. The kernel shows one surface a swap (kernel/iokit.cpp, SwapEnd) and has no
// second plane to put a layer on. Without it Core Animation gives a Metal layer that fills
// much of the screen (MapKit's map) a plane of its own, layer 1 of the swap, under the rest
// of the screen in layer 2, and the map, shown alone and stretched, covered the whole screen.
func framebufferLayers() value {
	return vDict{{"MaxNumLayers", vU32(1)}, {"FullFrameRequired", vBool(true)}}
}

// powerd matches this IOPMPowerSource. The kernel overlays one host reading per
// request. Capacities are in mAh, except CurrentCapacity and MaxCapacity (percent).
// lcd says whether the tree's panel is lit from behind (an iPad mini's), not one whose
// pixels light themselves (the phone's, the watch's): its backlight node has the table of
// the backlight's current, which only such a panel has.
func lcd(dt *dtNode) bool {
	for _, c := range dt.children {
		if n, _ := c.prop("name"); cstr(n) == "backlight" {
			_, ok := c.prop("milliAmps2DACTablePart1")
			return ok
		}
	}
	return false
}

// The backlight's driver, which an LCD has (AppleARMBacklight), the child of the tree's
// backlight node as the framebuffer is of disp0. BrightnessControl and CoreBrightness, in
// backboardd, make the display's brightness modules only with it, and libEDR's server with
// them, which Core Animation asks at every change of the display's state and waits for
// where nobody serves it; SpringBoard's watchdog on the backlight ends it meanwhile. The
// driver says the range of its brightness and its panel's calibration, which a real one
// reads from the panel; here it is the product's own range, which the tree has (16.16
// fixed-point nits). The slider position travels on the panel link.
func backlightService(node *regNode, id *ids) *regNode {
	fixed := func(name string) uint64 {
		if v, _ := node.props.get(name); v != nil {
			if d, ok := v.(vData); ok && len(d) == 4 {
				return uint64(binary.LittleEndian.Uint32(d))
			}
		}
		return 0
	}
	most, mid, least := fixed("LmaxProduct"), fixed("LmidProduct"), fixed("LminProduct")
	level := func(min, max, v uint64) vDict {
		return vDict{{"min", vNum(min)}, {"max", vNum(max)}, {"value", vNum(v)}}
	}
	milli := func(f uint64) uint64 { return f * 1000 >> 16 }
	return service("AppleARMBacklight", "AppleARMBacklight", base, vDict{
		{"IOProviderClass", vStr("AppleARMIODevice")}, {"backlight-control", vBool(true)},
		{"IODisplayParameters", vDict{{"brightness", level(0, 0x10000, 0x8000)},
			{"BrightnessMilliNits", level(milli(least), milli(most), milli(mid))},
			{"BrightnessMicroAmps", level(0, milli(fixed("calibratedMaxCurrent")), milli(fixed("calibratedMidCurrent")))}}},
		{"backlight-calibration-parameters", vDict{{"lMaxProduct", vNum(most)}, {"lMidProduct", vNum(mid)},
			{"lMinProduct", vNum(least)}, {"lMaxPanel", vNum(most)}, {"lMidPanel", vNum(mid)},
			{"lMinPanel", vNum(least)}, {"milliAmps2NitsScaleFactor", vNum(1 << 16)}}}}, id)
}

func batteryService(id *ids) *regNode {
	return service("AppleSmartBattery", "AppleSmartBattery", cat(base, "IOPMPowerSource"),
		vDict{{"IOUserClientClass", vStr("AppleSmartBatteryManagerUserClient")},
			{"BatteryInstalled", vBool(false)}, {"ExternalConnected", vBool(false)},
			{"AppleRawExternalConnected", vBool(false)}, {"ExternalChargeCapable", vBool(false)},
			{"IsCharging", vBool(false)}, {"FullyCharged", vBool(false)}, {"AtCriticalLevel", vBool(false)},
			{"CurrentCapacity", vNum(0)}, {"MaxCapacity", vNum(100)},
			{"AppleRawCurrentCapacity", vNum(0)}, {"AppleRawMaxCapacity", vNum(3279)},
			{"NominalChargeCapacity", vNum(3279)}, {"DesignCapacity", vNum(3279)},
			{"Voltage", vNum(0)}, {"Amperage", vNum(0)}, {"InstantAmperage", vNum(0)},
			{"Temperature", vNum(0)}, {"CycleCount", vNum(0)},
			{"BatteryData", vDict{{"DesignCapacity", vNum(3279)}, {"NominalChargeCapacity", vNum(3279)},
				{"FullAvailableCapacity", vNum(3279)}, {"AppleRawMaxCapacity", vNum(3279)},
				{"AppleRawCurrentCapacity", vNum(0)}, {"StateOfCharge", vNum(0)},
				{"Voltage", vNum(0)}, {"CycleCount", vNum(0)}}},
			// Stable synthetic serial: Android's gauge does not report a battery serial.
			{"Serial", vStr("IDROIDBATTERY001")}}, id)
}

// ---- OSSerializeBinary ----

const (
	sDict, sArray, sNumber, sSymbol, sString, sData, sBool = 0x01000000, 0x02000000, 0x04000000, 0x08000000, 0x09000000, 0x0A000000, 0x0B000000
	sEnd                                                   = 0x80000000
)

type ser struct{ out []byte }

func (s *ser) word(w uint32) { s.out = le.AppendUint32(s.out, w) }
func hidService(id *ids, name, product string, page, usage uint64, extra vDict) *regNode {
	props := vDict{{"IOClass", vStr("IOHIDEventDriver")}, {"IOProviderClass", vStr("IOHIDInterface")},
		{"IOUserClientClass", vStr("IOHIDEventServiceUserClient")},
		{"HIDServiceSupport", vBool(true)}, {"Built-In", vBool(true)},
		{"Transport", vStr("SPI")}, {"Product", vStr(product)}, {"Manufacturer", vStr("Apple Inc.")},
		{"VendorID", vNum(0x05AC)}, {"ProductID", vNum(0)}, {"LocationID", vNum(0)},
		{"PrimaryUsagePage", vNum(page)}, {"PrimaryUsage", vNum(usage)},
		{"DeviceUsagePairs", vArray{vDict{{"DeviceUsagePage", vNum(page)}, {"DeviceUsage", vNum(usage)}}}},
		{"ReportInterval", vNum(8333)}}
	for _, e := range extra {
		props.set(e.k, e.v)
	}
	return &regNode{name: name, class: "IOHIDEventDriver", chain: cat(base, "IOHIDEventDriver", "IOHIDEventService"),
		planes: 1, id: id.take(), props: props}
}

// Motion: the AOP's sensors with the usage pairs the DeviceTree gives them (device-usage-page,
// device-usage of aop/iop-aop-nub/accel, gyro, compass), and what the AOP works out from them
// itself, as locationd looks it up: device motion on Apple's motion page (whose latest sample
// locationd reads through IOHIDLib's FastPath) and the sensor page's device orientation. All
// fed by the host's sensors.
// Apple Pencil stylus digitizer service (HID Digitizers page 0x0D, Stylus 0x20 / Pen 0x02).
func stylusService(id *ids) *regNode {
	return hidService(id, "stylus", "Apple Pencil", 0x0D, 0x20, vDict{
		{"DisplayIntegrated", vBool(true)},
		{"DeviceUsagePairs", vArray{
			vDict{{"DeviceUsagePage", vNum(0x0D)}, {"DeviceUsage", vNum(0x20)}},
			vDict{{"DeviceUsagePage", vNum(0x0D)}, {"DeviceUsage", vNum(0x02)}},
		}},
	})
}

func motionServices(id *ids) []*regNode {
	return []*regNode{hidService(id, "accel", "Accelerometer", 0xFF00, 0x03, nil),
		hidService(id, "gyro", "Gyro", 0xFF00, 0x09, nil),
		hidService(id, "compass", "Compass", 0xFF00, 0x0A, nil),
		hidService(id, "devicemotion", "Device Motion", 0xFF0C, 0x05, vDict{
			{"IOCFPlugInTypes", vDict{{"0B842ADD-C395-4352-95F6-6585EB515623", vStr("IOHIDFamily.kext/PlugIns/IOHIDLib.plugin")}}}}),
		hidService(id, "orientation", "Device Orientation", 0x20, 0x8A, nil)}
}

// The ring/silent switch: a telephony device whose Ringer key (0x2E) is down at ring. At start
// backboardd asks the built-in telephony device for the key, and without one it takes the
// switch for at silent: the ringer's HUD showed silent mode, on every boot. The kernel
// answers with the host's ringer mode.
func ringerService(id *ids) *regNode {
	return hidService(id, "ringer", "Ringer", 0x0B, 0x01, nil)
}

// Template for each external keyboard slot (iokit.cpp, add_devices). A keyboard
// service that says it is enabled by an event (as a Smart
// Keyboard's does) has backboardd read KeyboardEnabled whenever it sends a Keyboard Power key,
// and iOS keeps its software keyboard to the times it is off. The kernel answers for the
// property and sends the key when the host's keyboards come and go.
func keyboardService(id *ids) *regNode {
	return hidService(id, "keyboard", "Keyboard", 0x01, 0x06, vDict{
		{"Built-In", vBool(false)}, {"Transport", vStr("USB")}, {"CountryCode", vNum(0)}, {"StandardType", vNum(0)},
		{"KeyboardEnabledByEvent", vBool(true)}, {"KeyboardEnabled", vBool(false)},
		{"KeyboardEnabledEvent", vDict{{"EventType", vNum(3)}, {"UsagePage", vNum(0x07)}, {"Usage", vNum(0x66)}}}})
}

// The host's game controller, as an extended MFi gamepad: GameController takes a HID service
// for one by these properties (the ones the MFi personality and IOHIDEventDriver give a
// gamepad) and its elements, which have to be those of a gamepad with two sticks: the
// generic desktop's X, Y, Z and Rz and directional pad, the first ten buttons (A, B, X, Y,
// L1, R1, L2, R2, the sticks' buttons) and the consumer page's Home, Menu (AC Exit),
// Options (AC Properties) and Share (Record). These are keys on the gamepad itself,
// not on the phone's consumer-control service. One template for all controller slots.
func gamepadService(id *ids) *regNode {
	element := func(page, usage uint64) value {
		return vDict{{"UsagePage", vNum(page)}, {"Usage", vNum(usage)}}
	}
	elements := vArray{}
	for _, u := range []uint64{0x30, 0x31, 0x32, 0x35, 0x90, 0x91, 0x92, 0x93} {
		elements = append(elements, element(0x01, u))
	}
	for u := uint64(1); u <= 10; u++ {
		elements = append(elements, element(0x09, u))
	}
	keys := vArray{}
	for _, u := range []uint64{0x223, 0x204, 0x209, 0xb2} {
		keys = append(keys, element(0x0C, u))
	}
	return hidService(id, "gamepad", "Game Controller", 0x01, 0x05, vDict{
		{"Built-In", vBool(false)}, {"Transport", vStr("Bluetooth")}, {"Authenticated", vBool(true)},
		{"GameControllerSupport", vBool(true)}, {"GameControllerCategory", vStr("mfi")}, {"GameControllerType", vNum(1)},
		{"Keyboard", vDict{{"Elements", keys}}},
		{"GameControllerPointer", vDict{{"Elements", elements}}}})
}

// Template for each external mouse. The Mouse application collection contains a
// physical Pointer collection. Wheel and AC Pan are elements, not usage pairs.
func mouseService(id *ids) *regNode {
	element := func(page, usage uint64, relative bool) value {
		return vDict{{"UsagePage", vNum(page)}, {"Usage", vNum(usage)}, {"IsRelative", vBool(relative)}}
	}
	pointer := vArray{element(1, 0x30, true), element(1, 0x31, true)} // X, Y
	for button := uint64(1); button <= 8; button++ {
		pointer = append(pointer, element(9, button, false))
	}
	scroll := vArray{element(1, 0x38, true), element(0x0C, 0x238, true)}
	return hidService(id, "mouse", "Mouse", 1, 2, vDict{
		{"Built-In", vBool(false)}, {"Transport", vStr("USB")},
		{"DeviceUsagePairs", vArray{
			vDict{{"DeviceUsagePage", vNum(1)}, {"DeviceUsage", vNum(2)}},
			vDict{{"DeviceUsagePage", vNum(1)}, {"DeviceUsage", vNum(1)}}}},
		{"RelativePointer", vDict{{"Elements", pointer}}}, {"Scroll", vDict{{"Elements", scroll}}},
		{"SupportedHIDEventMask", vNum(1<<17 | 1<<6)}, // pointer and scroll
		{"HIDPointerButtonCount", vU32(8)},
		{"HIDPointerAccelerationType", vStr("HIDMouseAcceleration")},
		{"HIDScrollAccelerationType", vStr("HIDMouseScrollAcceleration")},
		// IOHIDEventService's default resolutions in 16.16 fixed point.
		{"HIDPointerResolution", vU32(400 << 16)}, {"HIDScrollResolution", vU32(9 << 16)}})
}

func (s *ser) bytes(b []byte) {
	s.out = append(s.out, b...)
	for len(s.out)%4 != 0 {
		s.out = append(s.out, 0)
	}
}

func (s *ser) value(v value, last bool) {
	e := uint32(0)
	if last {
		e = sEnd
	}
	switch x := v.(type) {
	case vStr: // OSString: length without the NUL
		s.word(sString | e | uint32(len(x)))
		s.bytes([]byte(x))
	case vData:
		s.word(sData | e | uint32(len(x)))
		s.bytes(x)
	case vNum:
		s.word(sNumber | e | 64)
		s.out = le.AppendUint64(s.out, uint64(x))
	case vU32:
		s.word(sNumber | e | 32)
		s.out = le.AppendUint64(s.out, uint64(x))
	case vBool:
		b := uint32(0)
		if x {
			b = 1
		}
		s.word(sBool | e | b)
	case vDict:
		s.word(sDict | e | uint32(len(x)))
		for i, item := range x {
			kb := append([]byte(item.k), 0)
			s.word(sSymbol | uint32(len(kb)))
			s.bytes(kb)
			s.value(item.v, i == len(x)-1)
		}
	case vArray:
		s.word(sArray | e | uint32(len(x)))
		for i, item := range x {
			s.value(item, i == len(x)-1)
		}
	default:
		panic(fmt.Sprintf("registry: no serialization for %T", v))
	}
}

func nodeValue(n *regNode) value {
	var children vArray
	for _, c := range n.children {
		children = append(children, nodeValue(c))
	}
	if children == nil {
		children = vArray{}
	}
	return vDict{{"name", vStr(n.name)}, {"class", vStr(n.class)}, {"chain", strs(n.chain...)},
		{"id", vNum(n.id)}, {"planes", vNum(n.planes)}, {"props", n.props}, {"children", children}}
}

func serializeRegistry(root value) []byte {
	s := &ser{out: []byte{0xd3, 0, 0, 0}}
	s.value(root, true)
	return s.out
}

func readDeviceTree(path string) (*dtNode, []byte, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, nil, err
	}
	b := raw
	if len(b) > 0 && b[0] == 0x30 {
		if b, err = im4pPayload(b); err != nil {
			return nil, nil, err
		}
	}
	dt, err := parseDT(b)
	return dt, raw, err
}

// makeRegistry turns the device's DeviceTree (an IM4P, or its payload) into registry.bin.
func makeRegistry(devicetree, out string, camera bool) error {
	dt, _, err := readDeviceTree(devicetree)
	if err != nil {
		return err
	}
	var reg *regNode
	if isMacTree(dt) {
		reg = buildMacRegistry(dt)
	} else {
		reg = buildRegistry(dt, camera)
	}
	return os.WriteFile(out, serializeRegistry(nodeValue(reg)), 0o644)
}

// Bump whenever what buildRegistry makes changes: a root made before is made again at its
// next boot (refreshRegistry).
const registryVersion = "13\n"

// The same for what buildRegistry makes of a watch's tree alone, so that a change there makes
// the watches' registries again and leaves the phones' (which keep no tree to make one from
// where an older fwprep installed them).
const watchRegistryVersion = "3.2\n"

// The same for macOS roots.
const macRegistryVersion = "mac-5\n"

// And of an iPad's tree.
const padRegistryVersion = "pad-4\n"

// stampFor is the version a registry made from this tree is stamped with.
func stampFor(dt *dtNode) string {
	if m, _ := dt.prop("model"); strings.HasPrefix(cstr(m), "Watch") {
		return watchRegistryVersion
	} else if strings.HasPrefix(cstr(m), "Mac") {
		return macRegistryVersion
	} else if strings.HasPrefix(cstr(m), "iPad") {
		return padRegistryVersion
	}
	return registryVersion
}

// Where a root keeps its registry, the stamp of the version that made it, and the device
// tree it was made from.
const (
	registryDir   = "System/Library/Caches/idroid"
	registryFile  = "registry.bin"
	registryStamp = "registry.version"
	registryTree  = "DeviceTree"
)

// refreshRegistry makes the root's registry again when an older fwprep made it, or when
// registry.bin is missing or corrupt (e.g. zero-filled after a host crash while its tiny
// stamp survived): from the kept device tree, from a downloaded tree, or by updating the
// synthetic services in place.
func refreshRegistry(root, tree string) (bool, error) {
	dir := filepath.Join(root, registryDir)
	stamp, err := os.ReadFile(filepath.Join(dir, registryStamp))
	if err != nil && !os.IsNotExist(err) {
		return false, err
	}
	_, regErr := readRegistry(filepath.Join(dir, registryFile))
	regOK := regErr == nil
	dt, _, keptErr := readDeviceTree(filepath.Join(dir, registryTree))
	if keptErr == nil {
		if regOK && string(stamp) == stampFor(dt) {
			return false, nil
		}
		return true, writeRegistry(root, dir, dt, nil)
	}
	if regOK && err == nil && string(stamp) == registryVersion {
		return false, nil
	}
	if tree != "" {
		return true, installRegistry(root, tree)
	}
	if !os.IsNotExist(keptErr) {
		return false, fmt.Errorf("read retained device tree: %w", keptErr)
	}
	if !regOK {
		return false, fmt.Errorf("registry.bin is missing or invalid (%w) and no device tree is available", regErr)
	}
	switch string(stamp) {
	case "", "1\n", "2\n", "3\n", "4\n", "5\n", "6\n", "7\n", "8\n", "9\n", "10\n", "11\n", "12\n":
		return true, migrateRegistry(dir)
	default:
		return false, fmt.Errorf("cannot migrate registry version %q without its device tree", stamp)
	}
}

// installRegistry makes the root's registry from the device tree, and keeps the tree and
// the version beside it.
func installRegistry(root, tree string) error {
	dt, raw, err := readDeviceTree(tree)
	if err != nil {
		return err
	}
	dir := filepath.Join(root, registryDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	return writeRegistry(root, dir, dt, raw)
}

func writeRegistry(root, dir string, dt *dtNode, keepTree []byte) error {
	if keepTree != nil {
		if err := writeFileAtomic(filepath.Join(dir, registryTree), keepTree); err != nil {
			return err
		}
	}
	if err := writeIdentity(dir, dt); err != nil {
		return err
	}
	devID, err := loadDeviceIdentity(root)
	if err != nil && !errors.Is(err, errMalformedDeviceIdentity) {
		return fmt.Errorf("device identity: %w", err)
	}
	var reg *regNode
	if isMacTree(dt) {
		reg = buildMacRegistryWithIdentity(dt, devID)
	} else {
		reg = buildRegistryWithIdentity(dt, false, devID)
	}
	return writeRegistryAndStamp(dir, nodeValue(reg), stampFor(dt))
}

func writeRegistryAndStamp(dir string, v value, stamp string) error {
	if err := writeFileAtomic(filepath.Join(dir, registryFile), serializeRegistry(v)); err != nil {
		return err
	}
	return writeFileAtomic(filepath.Join(dir, registryStamp), []byte(stamp))
}

func writeFileAtomic(path string, data []byte) error {
	return writeFileAtomicMode(path, data, 0o644)
}

func writeFileAtomicMode(path string, data []byte, mode os.FileMode) error {
	tmp, err := os.CreateTemp(filepath.Dir(path), filepath.Base(path)+".tmp-*")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	if err := tmp.Chmod(mode); err != nil {
		tmp.Close()
		return err
	}
	_, writeErr := tmp.Write(data)
	var syncErr error
	if writeErr == nil {
		// Flush data extents before rename so a sudden host crash or kernel panic
		// cannot leave a renamed multi-MB file (launchd.plist, registry.bin) with
		// zero-filled blocks while its small version stamp survives (#1200, #1026).
		syncErr = tmp.Sync()
	}
	closeErr := tmp.Close()
	if writeErr != nil {
		return writeErr
	}
	if syncErr != nil {
		return syncErr
	}
	if closeErr != nil {
		return closeErr
	}
	return os.Rename(tmp.Name(), path)
}

func registryCmd(args []string) error {
	fl := flag.NewFlagSet("registry", flag.ExitOnError)
	root := fl.String("root", "", "the root whose registry to make again if an older fwprep made it")
	camera := fl.Bool("camera", false, "include the experimental D27 camera and preview scaler in an output registry")
	fl.Parse(args)
	if *root != "" {
		if *camera || fl.NArg() > 1 {
			usage()
		}
		made, err := refreshRegistry(*root, fl.Arg(0))
		if made {
			fmt.Println("registry: made again")
		}
		return err
	}
	if fl.NArg() != 2 {
		usage()
	}
	return makeRegistry(fl.Arg(0), fl.Arg(1), *camera)
}
