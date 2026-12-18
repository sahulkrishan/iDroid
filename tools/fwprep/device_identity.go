// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"crypto/rand"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
)

// Per-installation hardware identity stored in the writable Data volume so every installation
// gets its own clean-room serial, MLB serial, platform UUID, ECID, and locally administered
// unicast MAC addresses that persist across app updates and registry rebuilds.
const (
	deviceIdentityRelPath     = "private/var/db/idroid/device-identity"
	deviceIdentityLockRelPath = "private/var/db/idroid/.device-identity.lock"
	serialFirstAlphabet       = "CDFGHJKMNP"
	serialAlphabet            = "0123456789ACDEFGHJKLMNPQRTUVWXYZ"
)

var errMalformedDeviceIdentity = errors.New("malformed device identity")

type deviceIdentity struct {
	Serial  string
	MLB     string
	UUID    string
	ECID    uint64
	MacWifi [6]byte
	MacBT   [6]byte
	MacEth  [6]byte
}

func randomChoice(alphabet string) (byte, error) {
	// Rejection sampling keeps every symbol uniform without modulo bias.
	n := len(alphabet)
	limit := 256 - (256 % n)
	var b [1]byte
	for {
		if _, err := rand.Read(b[:]); err != nil {
			return 0, err
		}
		if int(b[0]) < limit {
			return alphabet[int(b[0])%n], nil
		}
	}
}

func generateAlphaCode(length int) (string, error) {
	buf := make([]byte, length)
	c, err := randomChoice(serialFirstAlphabet)
	if err != nil {
		return "", err
	}
	buf[0] = c
	for i := 1; i < length; i++ {
		c, err = randomChoice(serialAlphabet)
		if err != nil {
			return "", err
		}
		buf[i] = c
	}
	return string(buf), nil
}

func generateUUIDv4() (string, error) {
	var b [16]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", err
	}
	b[6] = (b[6] & 0x0f) | 0x40 // RFC 4122 version 4
	b[8] = (b[8] & 0x3f) | 0x80 // RFC 4122 variant 1
	return fmt.Sprintf("%08X-%04X-%04X-%04X-%012X",
		binary.BigEndian.Uint32(b[0:4]),
		binary.BigEndian.Uint16(b[4:6]),
		binary.BigEndian.Uint16(b[6:8]),
		binary.BigEndian.Uint16(b[8:10]),
		b[10:16]), nil
}

func generateECID() (uint64, error) {
	var b [8]byte
	for {
		if _, err := rand.Read(b[:]); err != nil {
			return 0, err
		}
		// Keep top 16 bits clear like real 48-bit Apple Silicon chip IDs, never zero.
		v := binary.LittleEndian.Uint64(b[:]) & 0x0000FFFFFFFFFFFF
		if v != 0 {
			return v, nil
		}
	}
}

func generateMACSet() (wifi, bt, eth [6]byte, err error) {
	for {
		if _, err = rand.Read(wifi[:]); err != nil {
			return wifi, bt, eth, err
		}
		// Locally administered (bit 1 = 1), unicast (bit 0 = 0): valid IEEE 802 LAA,
		// guaranteed not to collide with any vendor-assigned OUI.
		wifi[0] = (wifi[0] & 0xFC) | 0x02
		if wifi[1] != 0 || wifi[2] != 0 || wifi[3] != 0 || wifi[4] != 0 || wifi[5] != 0 {
			break
		}
	}
	bt = wifi
	bt[5] = wifi[5] + 1
	eth = wifi
	eth[5] = wifi[5] + 2
	return wifi, bt, eth, nil
}

func generateDeviceIdentity() (*deviceIdentity, error) {
	serial, err := generateAlphaCode(12)
	if err != nil {
		return nil, err
	}
	mlb, err := generateAlphaCode(17)
	if err != nil {
		return nil, err
	}
	uuid, err := generateUUIDv4()
	if err != nil {
		return nil, err
	}
	ecid, err := generateECID()
	if err != nil {
		return nil, err
	}
	wifi, bt, eth, err := generateMACSet()
	if err != nil {
		return nil, err
	}
	return &deviceIdentity{
		Serial:  serial,
		MLB:     mlb,
		UUID:    uuid,
		ECID:    ecid,
		MacWifi: wifi,
		MacBT:   bt,
		MacEth:  eth,
	}, nil
}

func formatMAC(m [6]byte) string {
	return fmt.Sprintf("%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5])
}

func parseMAC(s string) ([6]byte, bool) {
	var out [6]byte
	parts := strings.Split(strings.TrimSpace(s), ":")
	if len(parts) != 6 {
		return out, false
	}
	allZero := true
	for i, p := range parts {
		if len(p) != 2 {
			return out, false
		}
		b, err := hex.DecodeString(p)
		if err != nil || len(b) != 1 {
			return out, false
		}
		out[i] = b[0]
		if b[0] != 0 {
			allZero = false
		}
	}
	// Reject multicast and all-zero addresses.
	if allZero || (out[0]&0x01) != 0 {
		return out, false
	}
	return out, true
}

func isValidCode(s string, minLen, maxLen int) bool {
	if len(s) < minLen || len(s) > maxLen {
		return false
	}
	for i := 0; i < len(s); i++ {
		c := s[i]
		if !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) {
			return false
		}
	}
	return true
}

func normalizeUUID(s string) (string, bool) {
	s = strings.ToUpper(strings.TrimSpace(s))
	if len(s) != 36 {
		return "", false
	}
	allZero := true
	for i := 0; i < len(s); i++ {
		if i == 8 || i == 13 || i == 18 || i == 23 {
			if s[i] != '-' {
				return "", false
			}
			continue
		}
		c := s[i]
		if !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')) {
			return "", false
		}
		if c != '0' {
			allZero = false
		}
	}
	if allZero {
		return "", false
	}
	return s, true
}

func (id *deviceIdentity) marshal() []byte {
	var b strings.Builder
	fmt.Fprintf(&b, "serial=%s\n", id.Serial)
	fmt.Fprintf(&b, "mlb=%s\n", id.MLB)
	fmt.Fprintf(&b, "uuid=%s\n", id.UUID)
	fmt.Fprintf(&b, "ecid=%016X\n", id.ECID)
	fmt.Fprintf(&b, "mac_wifi=%s\n", formatMAC(id.MacWifi))
	fmt.Fprintf(&b, "mac_bt=%s\n", formatMAC(id.MacBT))
	fmt.Fprintf(&b, "mac_eth=%s\n", formatMAC(id.MacEth))
	return []byte(b.String())
}

func parseDeviceIdentity(raw []byte) (*deviceIdentity, error) {
	var id deviceIdentity
	var seenSerial, seenMLB, seenUUID, seenECID, seenWifi, seenBT, seenEth bool
	for _, line := range strings.Split(string(raw), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		k, v, ok := strings.Cut(line, "=")
		if !ok {
			continue
		}
		k = strings.TrimSpace(k)
		v = strings.TrimSpace(v)
		switch k {
		case "serial":
			up := strings.ToUpper(v)
			if !isValidCode(up, 1, 32) {
				return nil, fmt.Errorf("%w: invalid serial %q", errMalformedDeviceIdentity, v)
			}
			id.Serial = up
			seenSerial = true
		case "mlb":
			up := strings.ToUpper(v)
			if !isValidCode(up, 1, 32) {
				return nil, fmt.Errorf("%w: invalid mlb %q", errMalformedDeviceIdentity, v)
			}
			id.MLB = up
			seenMLB = true
		case "uuid":
			norm, ok := normalizeUUID(v)
			if !ok {
				return nil, fmt.Errorf("%w: invalid uuid %q", errMalformedDeviceIdentity, v)
			}
			id.UUID = norm
			seenUUID = true
		case "ecid":
			if len(v) == 0 || len(v) > 16 {
				return nil, fmt.Errorf("%w: invalid ecid %q", errMalformedDeviceIdentity, v)
			}
			ecid, err := strconv.ParseUint(v, 16, 64)
			if err != nil || ecid == 0 {
				return nil, fmt.Errorf("%w: invalid ecid %q", errMalformedDeviceIdentity, v)
			}
			id.ECID = ecid
			seenECID = true
		case "mac_wifi":
			m, ok := parseMAC(v)
			if !ok {
				return nil, fmt.Errorf("%w: invalid mac_wifi %q", errMalformedDeviceIdentity, v)
			}
			id.MacWifi = m
			seenWifi = true
		case "mac_bt":
			m, ok := parseMAC(v)
			if !ok {
				return nil, fmt.Errorf("%w: invalid mac_bt %q", errMalformedDeviceIdentity, v)
			}
			id.MacBT = m
			seenBT = true
		case "mac_eth":
			m, ok := parseMAC(v)
			if !ok {
				return nil, fmt.Errorf("%w: invalid mac_eth %q", errMalformedDeviceIdentity, v)
			}
			id.MacEth = m
			seenEth = true
		}
	}
	if !seenSerial || !seenMLB || !seenUUID || !seenECID || !seenWifi || !seenBT || !seenEth {
		return nil, fmt.Errorf("%w: incomplete device identity", errMalformedDeviceIdentity)
	}
	return &id, nil
}

// loadDeviceIdentity reads the persisted per-installation identity from root, returning
// (nil, nil) if none has been created yet. Filesystem/permission errors are returned as-is;
// corrupt content errors wrap errMalformedDeviceIdentity.
func loadDeviceIdentity(root string) (*deviceIdentity, error) {
	if root == "" {
		return nil, nil
	}
	raw, err := os.ReadFile(filepath.Join(root, deviceIdentityRelPath))
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	return parseDeviceIdentity(raw)
}

func flockExclusive(fd int) error {
	for {
		err := syscall.Flock(fd, syscall.LOCK_EX)
		if err != syscall.EINTR {
			return err
		}
	}
}

// ensureDeviceIdentity returns the installation's persisted identity under root, creating and
// atomically persisting a fresh random one if absent or confirmed malformed. Filesystem read
// errors preserve any existing file and fail cleanly; concurrent first initializers serialize
// through a lock file and reload the winning identity.
func ensureDeviceIdentity(root string) (*deviceIdentity, error) {
	if id, err := loadDeviceIdentity(root); err == nil && id != nil {
		return id, nil
	} else if err != nil && !errors.Is(err, errMalformedDeviceIdentity) {
		return nil, err
	}

	dst := filepath.Join(root, deviceIdentityRelPath)
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return nil, err
	}
	lockPath := filepath.Join(root, deviceIdentityLockRelPath)
	lockFile, err := os.OpenFile(lockPath, os.O_CREATE|os.O_RDWR, 0o644)
	if err != nil {
		return nil, err
	}
	defer lockFile.Close()
	if err := flockExclusive(int(lockFile.Fd())); err != nil {
		return nil, err
	}
	defer syscall.Flock(int(lockFile.Fd()), syscall.LOCK_UN)

	// Re-check under the lock so concurrent callers reload the winning identity.
	if id, err := loadDeviceIdentity(root); err == nil && id != nil {
		return id, nil
	} else if err != nil && !errors.Is(err, errMalformedDeviceIdentity) {
		return nil, err
	}

	id, err := generateDeviceIdentity()
	if err != nil {
		return nil, err
	}
	if err := writeFileAtomic(dst, id.marshal()); err != nil {
		return nil, err
	}
	return id, nil
}

// applyIdentityFills overlays id's per-installation values onto a DeviceTree fill map.
func applyIdentityFills(dst map[string][]byte, id *deviceIdentity) map[string][]byte {
	if id == nil {
		return dst
	}
	out := make(map[string][]byte, len(dst)+7)
	for k, v := range dst {
		out[k] = v
	}
	out["serial-number"] = append([]byte(id.Serial), 0)
	out["mlb-serial-number"] = append([]byte(id.MLB), 0)
	out["unique-chip-id"] = u64(id.ECID)
	out["mac-address-wifi0"] = append([]byte(nil), id.MacWifi[:]...)
	out["mac-address-bluetooth0"] = append([]byte(nil), id.MacBT[:]...)
	out["mac-address-ethernet0"] = append([]byte(nil), id.MacEth[:]...)
	out["local-mac-address"] = append([]byte(nil), id.MacWifi[:]...)
	return out
}
