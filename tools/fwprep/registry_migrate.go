// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"fmt"
	"os"
	"path/filepath"
)

// Reads the subset of OSSerializeBinary emitted by ser.value. Keeping the ordered
// values and number widths preserves the original device-tree entries on rewrite.
type registryReader struct {
	data []byte
}

func (r *registryReader) take(n int) ([]byte, error) {
	if n > len(r.data) {
		return nil, fmt.Errorf("truncated registry")
	}
	b := r.data[:n]
	r.data = r.data[n:]
	return b, nil
}

func (r *registryReader) value(depth int) (value, error) {
	if depth > 128 {
		return nil, fmt.Errorf("registry is nested too deeply")
	}
	b, err := r.take(4)
	if err != nil {
		return nil, err
	}
	tag := le.Uint32(b) &^ sEnd
	kind, n := tag&0x7f000000, int(tag&0x00ffffff)
	switch kind {
	case sString, sSymbol, sData:
		b, err = r.take((n + 3) &^ 3)
		if err != nil {
			return nil, err
		}
		if kind == sData {
			return vData(b[:n]), nil
		}
		if kind == sSymbol {
			if n == 0 || b[n-1] != 0 {
				return nil, fmt.Errorf("invalid registry symbol")
			}
			n--
		}
		return vStr(b[:n]), nil
	case sNumber:
		b, err = r.take(8)
		if err != nil {
			return nil, err
		}
		switch n {
		case 32:
			return vU32(le.Uint64(b)), nil
		case 64:
			return vNum(le.Uint64(b)), nil
		}
	case sBool:
		if n <= 1 {
			return vBool(n == 1), nil
		}
	case sDict, sArray:
		count := n
		if kind == sDict {
			count *= 2
		}
		if count > len(r.data)/4 {
			return nil, fmt.Errorf("truncated registry collection")
		}
		items := make(vArray, count)
		for i := range items {
			if items[i], err = r.value(depth + 1); err != nil {
				return nil, err
			}
		}
		if kind == sArray {
			return items, nil
		}
		dict := make(vDict, n)
		for i := range dict {
			key, ok := items[2*i].(vStr)
			if !ok {
				return nil, fmt.Errorf("invalid registry dictionary key")
			}
			dict[i] = kv{string(key), items[2*i+1]}
		}
		return dict, nil
	}
	return nil, fmt.Errorf("unsupported registry tag %#x", tag)
}

func registryNodes(v value) (vDict, vArray, bool) {
	node, ok := v.(vDict)
	if !ok {
		return nil, nil, false
	}
	children, _ := node.get("children")
	nodes, ok := children.(vArray)
	return node, nodes, ok
}

func maxRegistryID(v value) uint64 {
	node, children, _ := registryNodes(v)
	id, _ := node.get("id")
	maxID, _ := id.(vNum)
	for _, child := range children {
		maxID = max(maxID, vNum(maxRegistryID(child)))
	}
	return uint64(maxID)
}

// Legacy local IPSW installs only have the generated registry. Refresh synthetic
// services under AppleARMPE, preserving their IDs and all other registry entries.
func migrateRegistry(dir string) error {
	path := filepath.Join(dir, registryFile)
	v, err := readRegistry(path)
	if err != nil {
		return err
	}
	_, children, _ := registryNodes(v)
	for _, child := range children {
		platform, services, ok := registryNodes(child)
		class, _ := platform.get("class")
		if !ok || class != vStr("AppleARMPE") {
			continue
		}
		next := &ids{maxRegistryID(v) + 1}
		battery, names := false, map[value]bool{}
		for i, service := range services {
			node, _, _ := registryNodes(service)
			class, _ := node.get("class")
			name, _ := node.get("name")
			names[name] = true
			var replace func(*ids) *regNode
			switch {
			case class == vStr("AppleSmartBattery"):
				replace = batteryService
				battery = true
			case name == vStr("gamepad"):
				replace = gamepadService
			case name == vStr("mouse"):
				replace = mouseService
			default:
				continue
			}
			entryID, _ := node.get("id")
			id, ok := entryID.(vNum)
			if !ok {
				return fmt.Errorf("invalid %v registry ID", name)
			}
			services[i] = nodeValue(replace(&ids{uint64(id)}))
		}
		if !battery {
			services = append(services, nodeValue(batteryService(next)))
		}
		for _, n := range append(motionServices(&ids{}), ringerService(&ids{}), keyboardService(&ids{}), gamepadService(&ids{}), mouseService(&ids{})) {
			if !names[vStr(n.name)] {
				n.id = next.take()
				services = append(services, nodeValue(n))
			}
		}
		// The children key already exists on the parsed node.
		platform.set("children", services)
		singleFramebufferLayer(v)
		addBacklightControl(v, next)
		return writeRegistryAndStamp(dir, v, registryVersion)
	}
	return fmt.Errorf("registry has no AppleARMPE node")
}

// singleFramebufferLayer gives every framebuffer service in the registry the one full-frame
// layer buildRegistry gives it (framebufferLayers).
func singleFramebufferLayer(v value) {
	node, children, ok := registryNodes(v)
	if !ok {
		return
	}
	if class, _ := node.get("class"); class == vStr("IOMobileFramebufferShim") {
		if props, i := node.get("props"); i >= 0 {
			if d, ok := props.(vDict); ok {
				d.set("IOMFBNumLayers", framebufferLayers())
				node[i].v = d
			}
		}
	}
	for _, child := range children {
		singleFramebufferLayer(child)
	}
}

func readRegistry(path string) (value, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	if len(b) < 4 || le.Uint32(b) != 0xd3 {
		return nil, fmt.Errorf("invalid registry signature")
	}
	r := registryReader{data: b[4:]}
	v, err := r.value(0)
	if err != nil {
		return nil, err
	}
	_, _, ok := registryNodes(v)
	if !ok || len(r.data) != 0 {
		return nil, fmt.Errorf("invalid registry root")
	}
	return v, nil
}

// Old phone roots can lack the separate DeviceTree file. Their registry still
// holds the panel properties needed by backlightService.
func addBacklightControl(v value, next *ids) {
	node, children, ok := registryNodes(v)
	if !ok {
		return
	}
	if name, _ := node.get("name"); name == vStr("backlight") {
		for _, child := range children {
			service, _, _ := registryNodes(child)
			if class, _ := service.get("class"); class == vStr("AppleARMBacklight") {
				return
			}
		}
		props, _ := node.get("props")
		if d, ok := props.(vDict); ok {
			service := backlightService(&regNode{props: d}, next)
			node.set("children", append(children, nodeValue(service)))
		}
		return
	}
	for _, child := range children {
		addBacklightControl(child, next)
	}
}
