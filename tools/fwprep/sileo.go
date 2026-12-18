// SPDX-License-Identifier: GPL-3.0-or-later

package main

// The rootless bootstrap of the opt-in Sileo setting. iDroid carries neither Procursus's
// bootstrap nor Sileo: the app downloads both from their projects when the user turns the
// setting on, and this file says which files those are (sileoInputs: where each comes from,
// its size and its SHA-256) and makes of the two one tar archive of what goes under
// /private/var/jb, which the app unpacks (SileoBootstrap.java).
//
// The archive is the bootstrap's var/jb, then the package's var/jb over it, with the
// package entered in dpkg's status database and its file list, as dpkg would have left
// them, and commands for restarting SpringBoard that work in iDroid for a root without
// idroid-pkgclient (the app replaces them with it when it is there).

import (
	"archive/tar"
	"bufio"
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/klauspost/compress/zstd"
	"github.com/ulikunitz/xz"
)

type sileoInput struct {
	name   string // the file's name in the directory of downloads
	size   int64
	sha256 string
	url    string
}

// A new version of either is a new URL with its size and checksum, together.
var sileoInputs = []sileoInput{
	{
		name:   "bootstrap-iphoneos-arm64.tar.zst",
		size:   20772810,
		sha256: "8354c3aa1ecdad8ebc47d9a76dfca6f830a2b757278068bd33b98bf1d638a9cb",
		url:    "https://apt.procurs.us/bootstraps/1900/bootstrap-iphoneos-arm64.tar.zst",
	},
	{
		name:   "org.coolstar.sileo_2.5.1_iphoneos-arm64.deb",
		size:   2909972,
		sha256: "8e3c90e5a7d32f4ca207a0ac30d3cfa8a13dca86a2b4e11cb3f9e5c68d7bc97a",
		url:    "https://github.com/Sileo/Sileo/releases/download/2.5.1/org.coolstar.sileo_2.5.1_iphoneos-arm64.deb",
	},
}

func sileoCmd(args []string) error {
	switch {
	case len(args) == 1 && args[0] == "list":
		for _, in := range sileoInputs {
			fmt.Printf("%s\t%d\t%s\t%s\n", in.name, in.size, in.sha256, in.url)
		}
		return nil
	case len(args) == 2 && args[0] == "tar":
		// Standard output is the archive: an error is not to be written into it (main does).
		out := bufio.NewWriterSize(os.Stdout, 1<<20)
		err := sileoTar(args[1], sileoInputs, out)
		if err == nil {
			err = out.Flush()
		}
		if err != nil {
			fmt.Fprintln(os.Stderr, "fwprep:", err)
			os.Exit(1)
		}
		return nil
	}
	usage()
	return nil
}

// sileoTar writes the archive of /private/var/jb made of the downloads in dir. Nothing is
// written before both files are known to be the ones sileoInputs names.
func sileoTar(dir string, inputs []sileoInput, w io.Writer) error {
	for _, in := range inputs {
		if err := sileoVerify(filepath.Join(dir, in.name), in); err != nil {
			return err
		}
	}
	control, data, err := debMembers(filepath.Join(dir, inputs[1].name))
	if err != nil {
		return err
	}
	stanza, err := debControl(control)
	if err != nil {
		return err
	}

	tw := tar.NewWriter(w)
	bootstrap, err := os.Open(filepath.Join(dir, inputs[0].name))
	if err != nil {
		return err
	}
	defer bootstrap.Close()
	zr, err := zstd.NewReader(bufio.NewReaderSize(bootstrap, 1<<20))
	if err != nil {
		return err
	}
	defer zr.Close()
	// The package's stanza goes into the bootstrap's status database where the archive has it.
	if _, err := copyJB(tw, tar.NewReader(zr), func(name string, body []byte) []byte {
		if name != "Library/dpkg/status" {
			return nil
		}
		body = holdLaunchctl(body)
		if bytes.Contains(body, []byte("Package: org.coolstar.sileo\n")) {
			return body
		}
		return appendStanza(body, stanza)
	}); err != nil {
		return fmt.Errorf("%s: %w", inputs[0].name, err)
	}

	dr, err := decompressed(data.name, data.body)
	if err != nil {
		return err
	}
	files, err := copyJB(tw, tar.NewReader(dr), nil)
	if err != nil {
		return fmt.Errorf("%s: %w", inputs[1].name, err)
	}
	// dpkg's list of the package's files: paths in the guest, the directories above them too.
	list := "/var\n/var/jb\n"
	for _, f := range files {
		list += "/var/jb/" + f + "\n"
	}
	if err := tarFile(tw, "Library/dpkg/info/org.coolstar.sileo.list", 0644, []byte(list)); err != nil {
		return err
	}
	for _, s := range sileoShims {
		if err := tarFile(tw, s.name, 0755, []byte(s.body)); err != nil {
			return err
		}
	}
	return tw.Close()
}

func sileoVerify(path string, in sileoInput) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	h := sha256.New()
	n, err := io.Copy(h, f)
	if err != nil {
		return err
	}
	if n != in.size || hex.EncodeToString(h.Sum(nil)) != in.sha256 {
		return fmt.Errorf("%s is not the file from %s (size or SHA-256 differs)", in.name, in.url)
	}
	return nil
}

// jbName is an archive member's path under var/jb, or "" for one that is not under it.
func jbName(name string) string {
	name = strings.TrimSuffix(filepath.ToSlash(filepath.Clean("/"+name)), "/")
	for _, prefix := range []string{"/private/var/jb/", "/var/jb/"} {
		if rest, ok := strings.CutPrefix(name, prefix); ok {
			return rest
		}
	}
	return ""
}

// copyJB copies the members under var/jb of one archive to another, named from var/jb.
// rewrite, if any, may give other contents for a regular file (nil leaves it as it is).
// It returns the names it wrote.
func copyJB(tw *tar.Writer, tr *tar.Reader, rewrite func(name string, body []byte) []byte) ([]string, error) {
	var names []string
	for {
		h, err := tr.Next()
		if err == io.EOF {
			return names, nil
		}
		if err != nil {
			return nil, err
		}
		name := jbName(h.Name)
		if name == "" {
			continue
		}
		out := &tar.Header{
			Typeflag: h.Typeflag,
			Name:     name,
			Linkname: h.Linkname,
			Mode:     h.Mode & 07777,
			ModTime:  h.ModTime,
			Format:   tar.FormatPAX,
		}
		var body io.Reader
		switch h.Typeflag {
		case tar.TypeDir:
			out.Name += "/"
		case tar.TypeSymlink:
		case tar.TypeLink:
			if out.Linkname = jbName(h.Linkname); out.Linkname == "" {
				continue
			}
		case tar.TypeReg:
			out.Size = h.Size
			body = tr
			if rewrite != nil && h.Size < 16<<20 {
				b, err := io.ReadAll(tr)
				if err != nil {
					return nil, err
				}
				if changed := rewrite(name, b); changed != nil {
					b = changed
				}
				out.Size = int64(len(b))
				body = bytes.NewReader(b)
			}
		default:
			continue
		}
		if err := tw.WriteHeader(out); err != nil {
			return nil, err
		}
		if body != nil {
			if _, err := io.Copy(tw, body); err != nil {
				return nil, err
			}
		}
		names = append(names, name)
	}
}

func tarFile(tw *tar.Writer, name string, mode int64, body []byte) error {
	if err := tw.WriteHeader(&tar.Header{
		Typeflag: tar.TypeReg, Name: name, Mode: mode, Size: int64(len(body)), Format: tar.FormatPAX,
	}); err != nil {
		return err
	}
	_, err := tw.Write(body)
	return err
}

// holdLaunchctl keeps apt from putting the bootstrap's launchctl back over the command that
// works here: the package is held, at a version no repository has.
func holdLaunchctl(status []byte) []byte {
	lines := strings.Split(string(status), "\n")
	in := false
	for i, line := range lines {
		switch {
		case strings.HasPrefix(line, "Package: "):
			in = line == "Package: launchctl"
		case in && line == "Status: install ok installed":
			lines[i] = "Status: hold ok installed"
		case in && strings.HasPrefix(line, "Version: "):
			lines[i] = "Version: 99:1.2.0-idroid"
		}
	}
	return []byte(strings.Join(lines, "\n"))
}

// appendStanza adds a package's stanza to a status database, a blank line between stanzas.
func appendStanza(status []byte, stanza string) []byte {
	s := strings.TrimRight(string(status), "\n")
	if s != "" {
		s += "\n\n"
	}
	return []byte(s + stanza + "\n")
}

type debMember struct {
	name string
	body []byte
}

// debMembers reads a Debian package (an ar archive) for its control and data archives.
func debMembers(path string) (control, data debMember, err error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return control, data, err
	}
	const magic = "!<arch>\n"
	if !bytes.HasPrefix(raw, []byte(magic)) {
		return control, data, fmt.Errorf("%s: not a Debian package", filepath.Base(path))
	}
	for off := len(magic); off+60 <= len(raw); {
		hdr := raw[off : off+60]
		name := strings.TrimSuffix(strings.TrimRight(string(hdr[:16]), " "), "/")
		size, perr := strconv.Atoi(strings.TrimRight(string(hdr[48:58]), " "))
		off += 60
		if perr != nil || size < 0 || size > len(raw)-off {
			return control, data, fmt.Errorf("%s: damaged Debian package", filepath.Base(path))
		}
		m := debMember{name, raw[off : off+size]}
		switch {
		case strings.HasPrefix(name, "control.tar"):
			control = m
		case strings.HasPrefix(name, "data.tar"):
			data = m
		}
		off += size + size&1
	}
	if control.body == nil || data.body == nil {
		return control, data, fmt.Errorf("%s: no control or data archive", filepath.Base(path))
	}
	return control, data, nil
}

func decompressed(name string, body []byte) (io.Reader, error) {
	r := bytes.NewReader(body)
	switch filepath.Ext(name) {
	case ".tar":
		return r, nil
	case ".xz":
		return xz.NewReader(r)
	case ".gz":
		return gzip.NewReader(r)
	case ".zst":
		return zstd.NewReader(r)
	}
	return nil, fmt.Errorf("%s: compression not known", name)
}

// debControl is the package's stanza for dpkg's status database: its control file, as installed.
func debControl(control debMember) (string, error) {
	r, err := decompressed(control.name, control.body)
	if err != nil {
		return "", err
	}
	tr := tar.NewReader(r)
	for {
		h, err := tr.Next()
		if err != nil {
			return "", errors.New("Debian package without a control file")
		}
		if filepath.Clean(h.Name) != "control" {
			continue
		}
		raw, err := io.ReadAll(tr)
		if err != nil {
			return "", err
		}
		var b strings.Builder
		for _, line := range strings.Split(strings.TrimRight(string(raw), "\n"), "\n") {
			b.WriteString(line + "\n")
			if strings.HasPrefix(line, "Package:") {
				b.WriteString("Status: install ok installed\n")
			}
		}
		return strings.TrimRight(b.String(), "\n"), nil
	}
}

const sileoKillProc = `#!/var/jb/bin/sh
export PATH="/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:$PATH"
kill_proc() {
  name="$1"
  hit=0
  if command -v killall >/dev/null 2>&1; then
    killall -9 "$name" 2>/dev/null && hit=1 || true
  fi
  if [ "$hit" = "0" ] && command -v pkill >/dev/null 2>&1; then
    pkill -9 -x "$name" 2>/dev/null && hit=1 || true
  fi
  if [ "$hit" = "0" ]; then
    for pid in $(ps -ax -o pid=,comm= 2>/dev/null | awk -v n="$name" '$2 == n || $2 ~ ("/" n "$") { print $1 }'); do
      kill -9 "$pid" 2>/dev/null || true
    done
  fi
}
`

const sileoRestartAll = sileoKillProc + "kill_proc Preferences\nkill_proc SpringBoard\nkill_proc Sileo\nexit 0\n"

// The bootstrap's own sbreload, ldrestart, reboot and launchctl ask launchd for what this
// system's launchd does not do. These end the processes instead.
var sileoShims = []struct{ name, body string }{
	{"usr/bin/sbreload", sileoKillProc + "kill_proc SpringBoard\nexit 0\n"},
	{"usr/bin/ldrestart", sileoRestartAll},
	{"sbin/reboot", sileoRestartAll},
	{"usr/bin/launchctl", `#!/var/jb/bin/sh
export PATH="/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:$PATH"
case "${1:-}" in
  reboot)
    exec /var/jb/usr/bin/ldrestart
    ;;
  kickstart|stop)
    if printf '%s' "$*" | grep -qi "SpringBoard"; then
      exec /var/jb/usr/bin/sbreload
    fi
    exit 0
    ;;
  *)
    exit 0
    ;;
esac
`},
}
