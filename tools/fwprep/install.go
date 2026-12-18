// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"time"

	apfs "github.com/blacktop/go-apfs"
	"github.com/blacktop/go-apfs/types"
	"github.com/blacktop/go-plist"
)

// The IPSW and the members of it the app downloads, with their sizes unpacked: as in
// FirmwareDownload.java, which changes with them (it has the device tree's packed size).
const (
	ipswSize       = 11435790353
	systemImage    = "141-10327-223.dmg.aea"
	systemSize     = 8388608000
	cryptexImage   = "141-09773-235.dmg.aea"
	cryptexSize    = 2415919104
	deviceTree     = "DeviceTree.d27ap.im4p"
	deviceTreeDir  = "Firmware/all_flash/" // in the IPSW; the download keeps the base name
	deviceTreeSize = 51568
)

// A device's firmware: its IPSW and the members of it install reads. A watch has no OS
// cryptex: its shared cache is on the System volume.
type firmwareSet struct {
	ipswSize        int64
	systemImage     string
	systemSize      uint64
	cryptexImage    string // "" when the firmware has none
	cryptexSize     uint64
	appCryptexImage string // "" when the firmware has none (macOS Safari App cryptex)
	appCryptexSize  uint64
	deviceTree      string
	deviceTreeSize  uint64
}

const (
	phoneDevice = "iPhone14,7"
	macDevice   = "MacBookAir10,1"
)

// The firmwares install knows, by device. Device.java lists the same IPSW members.
var firmwares = map[string]firmwareSet{
	phoneDevice: {ipswSize, systemImage, systemSize, cryptexImage, cryptexSize, "", 0, deviceTree, deviceTreeSize},
	"Watch7,1":  {5578255034, "141-08453-168.dmg.aea", 5033164800, "", 0, "", 0, "DeviceTree.n207sap.im4p", 39613},
	// MacBook Air (M1): macOS 27.2.1 (26B131).
	macDevice: {25595954706, "141-12228-174.dmg.aea", 11274289152, "141-12293-176.dmg.aea", 2415919104, "141-12233-179.dmg", 54525952, "DeviceTree.j313ap.im4p", 43208},
	// iPad mini (6th generation), Wi-Fi: iPadOS 27.2.1 (24B156), laid out as the phone's.
	"iPad14,1": {11076975641, "141-10472-224.dmg.aea", 8053063680, "141-09336-234.dmg.aea", 2415919104, "", 0, "DeviceTree.j310ap.im4p", 40079},
}

// members are what install reads of the firmware's IPSW, the device tree first; the
// large AEA images are read in place, so they must be stored, not compressed.
func (f firmwareSet) members() []ipswMember {
	m := []ipswMember{{deviceTreeDir + f.deviceTree, f.deviceTreeSize, false}}
	if f.appCryptexImage != "" {
		m = append(m, ipswMember{f.appCryptexImage, f.appCryptexSize, false})
	}
	if f.cryptexImage != "" {
		m = append(m, ipswMember{f.cryptexImage, f.cryptexSize, true})
	}
	return append(m, ipswMember{f.systemImage, f.systemSize, true})
}

const (
	iosCacheDir = "System/Library/Caches/com.apple.dyld"
	macCacheDir = "System/Library/dyld"
)

// Only filter the volume that holds the cache. On the phone, writing the symbols
// just to remove them in prepareCache would cost another 1.25 GB.
func installEntries(system bool, cacheDir string) entryFilter {
	return func(dir string, entries []apfs.Entry) []apfs.Entry {
		if system && dir == "" {
			// The APFS driver's placeholder does not belong in the root.
			return slices.DeleteFunc(entries, func(e apfs.Entry) bool { return e.Name == ".file" })
		}
		if cacheDir == "" || dir != cacheDir {
			return entries
		}
		entries = slices.DeleteFunc(entries, func(e apfs.Entry) bool {
			return e.Type == uint16(types.DT_REG) && discardCacheFile(e.Name)
		})
		// The largest subcache sorts last by name. Start it alongside the others.
		for i, e := range entries {
			if strings.HasSuffix(e.Name, ".dyldlinkedit") {
				entries[0], entries[i] = entries[i], entries[0]
				break
			}
		}
		return entries
	}
}

// Rebase and rewrite each subcache while its pages are still hot. Waiting for the
// entire volume to be written can cost a second read of several GB on a phone.
func installOptions(dest string, system bool, cacheDir string) extractOptions {
	opts := extractOptions{filter: installEntries(system, cacheDir)}
	if cacheDir != "" {
		prefix := filepath.Join(dest, cacheDir) + "/"
		host := HostOptions()
		opts.afterWrite = func(path string) error {
			if name, ok := strings.CutPrefix(path, prefix); ok && cacheFileName.MatchString(name) {
				return prepareCacheFile(path, host, false)
			}
			return nil
		}
	}
	return opts
}

// install makes a root ikernel boots out of the downloaded members, in `root`, which must
// not exist yet or be what an interrupted install left (it is started over).
func install(args []string) error {
	fl := flag.NewFlagSet("install", flag.ExitOnError)
	firmware := fl.String("firmware", "", "directory of the downloaded members")
	root := fl.String("root", "", "the root to make")
	ikernel := fl.String("ikernel", "", "ikernel, which runs the firmware's newfs_apfs for the disk")
	local := fl.Bool("local-ipsw", false, "read a seekable IPSW on stdin or a passed descriptor")
	socket := fl.String("local-ipsw-socket", "", "private Unix socket for IPSW descriptor")
	keep := fl.Bool("keep", false, "keep the images afterwards")
	device := fl.String("device", phoneDevice, "the device the firmware is for")
	fl.Parse(args)
	if *firmware == "" || *root == "" || *ikernel == "" {
		usage()
	}
	fw, ok := firmwares[*device]
	if !ok {
		return fmt.Errorf("no firmware known for %s", *device)
	}
	img := func(name string) string { return filepath.Join(*firmware, name) }
	open := func(name string) (*image, error) { return openImage(img(name)) }
	if *local {
		if err := os.MkdirAll(*firmware, 0700); err != nil {
			return err
		}
		source := os.Stdin
		if *socket != "" {
			var err error
			source, err = receiveFirmwareFD(*socket)
			if err != nil {
				return err
			}
			defer source.Close()
		}
		archive, err := openLocalIPSW(source, fw)
		if err != nil {
			return err
		}
		tree, err := archive.tree()
		if err != nil {
			return err
		}
		// Keep the tiny device tree separate; large AEA members are never copied.
		if err := os.WriteFile(img(fw.deviceTree)+".local", tree, 0600); err != nil {
			return err
		}
		defer os.Remove(img(fw.deviceTree) + ".local")
		open = func(name string) (*image, error) {
			if !archive.isStored(name) {
				tmp := img(name) + ".local"
				if err := archive.extractFile(name, tmp); err != nil {
					return nil, err
				}
				im, err := openImage(tmp)
				os.Remove(tmp)
				return im, err
			}
			r, size, err := archive.section(name)
			if err != nil {
				return nil, err
			}
			return openImageSource(img(name), r, size)
		}
	}
	if err := os.RemoveAll(*root); err != nil {
		return err
	}

	// CI and the app's fwprep.log both capture stderr. Keep the progress
	// protocol on stdout independent of the timings.
	var current string
	var started time.Time
	step := func(name string) {
		if current != "" {
			fmt.Fprintf(os.Stderr, "fwprep: %s took %s\n", current, time.Since(started).Round(time.Millisecond))
		}
		current, started = name, time.Now()
		fmt.Println("step", name)
	}

	// The System volume, with what restore leaves of the Data volume under private/var.
	step("system")
	im, err := open(fw.systemImage)
	if err != nil {
		return err
	}
	systemCache := ""
	if fw.cryptexImage == "" {
		systemCache = iosCacheDir
	}
	err = extract(im, "", *root, installOptions(*root, true, systemCache), progressBytes)
	im.Close()
	if err != nil {
		return fmt.Errorf("system volume: %w", err)
	}

	// The OS cryptex, where the System volume's System/Cryptexes/OS points, and the shared
	// cache in it; without one the cache is on the System volume.
	cacheDir := filepath.Join(*root, systemCache)
	if fw.cryptexImage != "" {
		step("cryptex")
		im, err = open(fw.cryptexImage)
		if err != nil {
			return err
		}
		cryptexRoot := filepath.Join(*root, "private/preboot/Cryptexes/OS")
		cryptexCache := iosCacheDir
		if *device == macDevice {
			cryptexRoot = filepath.Join(*root, "System/Volumes/Preboot/Cryptexes/OS")
			cryptexCache = macCacheDir
		}
		err = extract(im, "", cryptexRoot, installOptions(cryptexRoot, false, cryptexCache), progressBytes)
		im.Close()
		if err != nil {
			return fmt.Errorf("OS cryptex: %w", err)
		}
		cacheDir = filepath.Join(cryptexRoot, cryptexCache)
		if *device == macDevice {
			linkDir := filepath.Join(*root, "System/Cryptexes")
			if err := os.MkdirAll(linkDir, 0o755); err != nil {
				return err
			}
			link := filepath.Join(linkDir, "OS")
			if _, lerr := os.Lstat(link); os.IsNotExist(lerr) {
				if err := os.Symlink("../Volumes/Preboot/Cryptexes/OS", link); err != nil {
					return err
				}
			}
		}
		if fw.appCryptexImage != "" {
			im, err = open(fw.appCryptexImage)
			if err != nil {
				return err
			}
			appCryptexRoot := filepath.Join(*root, "System/Volumes/Preboot/Cryptexes/App")
			err = extract(im, "", appCryptexRoot, extractOptions{}, progressBytes)
			im.Close()
			if err != nil {
				return fmt.Errorf("App cryptex: %w", err)
			}
			if *device == macDevice {
				linkDir := filepath.Join(*root, "System/Cryptexes")
				if err := os.MkdirAll(linkDir, 0o755); err != nil {
					return err
				}
				link := filepath.Join(linkDir, "App")
				if _, lerr := os.Lstat(link); os.IsNotExist(lerr) {
					if err := os.Symlink("../Volumes/Preboot/Cryptexes/App", link); err != nil {
						return err
					}
				}
			}
		}
	}

	step("cache")
	if err := patchCache(cacheDir); err != nil {
		return fmt.Errorf("shared cache: %w", err)
	}

	step("registry")
	if _, err := ensureDeviceIdentity(*root); err != nil {
		return fmt.Errorf("device identity: %w", err)
	}
	treePath := img(fw.deviceTree)
	if *local {
		treePath += ".local"
	}
	if err := installRegistry(*root, treePath); err != nil {
		return fmt.Errorf("registry: %w", err)
	}

	step("data")
	if *device == macDevice {
		if err := prepareMacOSData(*root); err != nil {
			return fmt.Errorf("macOS data volume: %w", err)
		}
	} else {
		if err := prepareData(*root, *ikernel, false); err != nil {
			return fmt.Errorf("data volume: %w", err)
		}
	}

	// What scripts/demo.sh marks a root it installed with.
	for _, f := range []string{".system-volume", "private/var/.data-volume"} {
		if err := os.WriteFile(filepath.Join(*root, f), nil, 0o644); err != nil {
			return err
		}
	}
	if !*keep && !*local {
		for _, name := range []string{fw.systemImage, fw.cryptexImage, fw.appCryptexImage} {
			if name == "" {
				continue
			}
			os.Remove(img(name))
			os.Remove(img(name) + ".key")
		}
	}
	step("done")
	return nil
}

func progressBytes(files, bytes int64) { fmt.Printf("progress %d %d\n", bytes, files) }

func writePlist(path string, v any) error {
	b, err := plist.Marshal(v, plist.BinaryFormat)
	if err != nil {
		return err
	}
	return os.WriteFile(path, b, 0o644)
}

func lastLines(b []byte, n int) string {
	lines := bytes.Split(bytes.TrimSpace(b), []byte("\n"))
	if len(lines) > n {
		lines = lines[len(lines)-n:]
	}
	return string(bytes.Join(lines, []byte("\n")))
}
