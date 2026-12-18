// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"encoding/binary"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	apfs "github.com/blacktop/go-apfs"
	"github.com/blacktop/go-apfs/types"
	"golang.org/x/sys/unix"

	"idroid/tools/fwprep/aea"
)

// image is an APFS image open for reading: a plain one, an AEA archive of one
// (decrypted as it is read with the key from Apple's key server), or an APFS-backed
// UDIF disk image (.dmg; HFS+ images are not read). Its source allows concurrent
// reads; an apfs.Reader does not, so each goroutine takes one of its own.
type image struct {
	path   string
	file   *os.File
	source io.ReaderAt
	size   int64
}

// workers is how many files are unpacked at once: one a processor.
var workers = runtime.NumCPU()

func openImage(path string) (*image, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	info, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, err
	}
	img, err := openImageSource(path, f, info.Size())
	if err != nil {
		f.Close()
		return nil, err
	}
	img.file = f
	return img, nil
}

func openImageSource(path string, source io.ReaderAt, size int64) (*image, error) {
	img := &image{path: path, source: source, size: size}
	magic := make([]byte, 4)
	if _, err := source.ReadAt(magic, 0); err == nil && string(magic) == "AEA1" {
		key, err := archiveKey(source, size, path+".key")
		if err != nil {
			return nil, err
		}
		r, err := aea.NewReader(source, size, key, (workers*8+32)<<20)
		if err != nil {
			return nil, fmt.Errorf("%s: %w", path, err)
		}
		img.source, img.size = archiveReader{r, path}, r.Size()
	} else if isUDIF(source, size) {
		d, err := openUDIF(source, size)
		if err != nil {
			return nil, fmt.Errorf("%s: %w", path, err)
		}
		part, n, err := apfsPartition(d, d.Size())
		if err != nil {
			return nil, fmt.Errorf("%s: %w", path, err)
		}
		img.source, img.size = part, n
	}
	return img, nil
}

// archiveReader names the archive in the errors of its reads: a segment that fails its
// check is found only when it is read, long after the archive opened, and the app takes
// the archive's path from the error to replace a damaged download.
type archiveReader struct {
	io.ReaderAt
	path string
}

func (r archiveReader) ReadAt(p []byte, off int64) (int, error) {
	n, err := r.ReaderAt.ReadAt(p, off)
	if err != nil && err != io.EOF {
		err = fmt.Errorf("%s: %w", r.path, err)
	}
	return n, err
}

func (img *image) reader() (*apfs.Reader, error) {
	r, err := apfs.OpenReader(img.source, img.size)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", img.path, err)
	}
	return r, nil
}

func (img *image) Close() error {
	if img.file != nil {
		return img.file.Close()
	}
	return nil
}

// archiveKey is the symmetric key of an AEA archive: unwrapped with the private key that
// Apple's key server publishes at the URL in the archive's metadata. The private key (a
// PEM, public like the URL) is kept in keyFile and taken from there when it is: a second
// try needs no network, nor one that has none (an app in the background on Android).
func archiveKey(f io.ReaderAt, size int64, keyFile string) ([]byte, error) {
	md, err := aea.ReadMetadata(f, size)
	if err != nil {
		return nil, err
	}
	if pem, err := os.ReadFile(keyFile); err == nil && len(pem) > 0 {
		if key, err := md.SymmetricKey(pem); err == nil {
			return key, nil
		}
	}
	keys, err := md.GetPrivateKey(nil)
	if err != nil {
		return nil, err
	}
	for _, pem := range keys {
		key, err := md.SymmetricKey(pem)
		if err != nil {
			return nil, err
		}
		os.WriteFile(keyFile, pem, 0o600) // a cache: without it, the next try fetches again
		return key, nil
	}
	return nil, fmt.Errorf("no private key for the archive")
}

func ls(args []string) error {
	if len(args) < 1 {
		usage()
	}
	img, err := openImage(args[0])
	if err != nil {
		return err
	}
	defer img.Close()
	r, err := img.reader()
	if err != nil {
		return err
	}
	path := ""
	if len(args) > 1 {
		path = args[1]
	}
	dir, err := r.Lookup(path)
	if err != nil {
		return err
	}
	entries, err := r.ReadDirID(dir.ID)
	if err != nil {
		return err
	}
	for _, e := range entries {
		f, err := r.OpenFileID(e.ID)
		if err != nil {
			fmt.Printf("?          %12s %s (%v)\n", "", e.Name, err)
			continue
		}
		fmt.Printf("%-11v %12d %s\n", f.Mode, f.Size, e.Name)
	}
	return nil
}

// Extraction ----------------------------------------------------------------------------

// The walker creates parent directories before handing their children to the workers.
// Empty directories (over 200,000 on the phone) can go straight to the workers too.

type fileJob struct {
	id        uint64
	path, rel string
	first     *fileTarget // nil for an empty directory
}

// All names of an inode share one write. Even if another worker gets there first,
// the contents always go to the first path, whose parent the walker already made.
type fileTarget struct {
	path string
	once sync.Once
	err  error
}

type entryFilter func(dir string, entries []apfs.Entry) []apfs.Entry

type extractOptions struct {
	filter     entryFilter
	afterWrite func(path string) error // once per inode, before making other names
	// meta: the files' and folders' extended attributes and modification times too, and the
	// guest's mode where the host's differs (disk images: hfs.go).
	meta       bool
	quarantine []byte
}

// metaReader is what meta needs of the volume (go-apfs-meta.patch).
type metaReader interface {
	Xattrs(id uint64, limit int64) ([]apfs.Xattr, error)
}

type volumeReader interface {
	ReadDirID(id uint64) ([]apfs.Entry, error)
	OpenFileID(id uint64) (*apfs.File, error)
	Readlink(id uint64) (string, error)
}

type extractor struct {
	extractOptions
	jobs    chan fileJob
	first   map[uint64]*fileTarget
	dirs    []dirMode // in walk order: set backwards, children before parents
	files   atomic.Int64
	bytes   atomic.Int64
	dropped atomic.Int64 // meta: extended attributes too large for the host
}

type dirMode struct {
	path  string
	mode  fs.FileMode
	mtime int64 // meta: nanoseconds since 1970
}

// extract copies the tree under `from` (a path in the image) into dest, with the files'
// permission bits, symbolic links and hard links. filter sees directories relative to from.
func extract(img *image, from, dest string, opts extractOptions, progress func(files, bytes int64)) error {
	walker, err := img.reader()
	if err != nil {
		return err
	}
	top, err := walker.Lookup(from)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(dest, 0o755); err != nil {
		return err
	}
	// fwprep extracts one volume at a time. Give new entries their final mode on
	// creation even under Android's 0077 umask, saving a chmod per entry. Defer
	// group/other write access until the file or directory is populated.
	oldMask := syscall.Umask(extractMask)
	defer syscall.Umask(oldMask)
	e := &extractor{extractOptions: opts, jobs: make(chan fileJob, 4096), first: map[uint64]*fileTarget{}}
	done := make(chan struct{})
	var reporter sync.WaitGroup
	if progress != nil {
		reporter.Go(func() {
			for {
				select {
				case <-done:
					return
				case <-tick():
					progress(e.files.Load(), e.bytes.Load())
				}
			}
		})
	}

	var wg sync.WaitGroup
	var failOnce sync.Once
	var failure error
	stop := make(chan struct{})
	fail := func(err error) {
		failOnce.Do(func() {
			failure = err
			close(stop)
		})
	}
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			r, err := img.reader()
			if err != nil {
				fail(err)
				return
			}
			buf := make([]byte, 1<<20)
			for job := range e.jobs {
				select {
				case <-stop:
					continue // drain
				default:
				}
				if err := e.unpack(r, buf, job); err != nil {
					fail(err)
				}
			}
		}()
	}
	walkErr := e.dir(walker, top.ID, dest, "", stop)
	close(e.jobs)
	wg.Wait()
	if walkErr != nil && failure == nil {
		failure = walkErr
	}
	if failure == nil {
		failure = e.finish()
	}
	if n := e.dropped.Load(); n > 0 {
		fmt.Fprintf(os.Stderr, "fwprep: %d extended attributes too large for this file system left out\n", n)
	}
	close(done)
	if progress != nil {
		reporter.Wait() // no late byte counts in the next step
		progress(e.files.Load(), e.bytes.Load())
	}
	return failure
}

func (e *extractor) dir(r volumeReader, id uint64, dest, rel string, stop <-chan struct{}) error {
	select {
	case <-stop:
		return nil // a worker failed: extract reports its error
	default:
	}
	entries, err := r.ReadDirID(id)
	if err != nil {
		return fmt.Errorf("%s: %w", rel, err)
	}
	if e.filter != nil {
		entries = e.filter(rel, entries)
	}
	if rel != "" {
		if len(entries) == 0 {
			select {
			case e.jobs <- fileJob{id: id, path: dest, rel: rel}:
			case <-stop:
			}
			return nil
		}
		if err := e.mkdir(r, id, dest, false); err != nil {
			return fmt.Errorf("%s: %w", rel, err)
		}
	}
	for _, ent := range entries {
		childRel := ent.Name
		if rel != "" {
			childRel = rel + "/" + ent.Name
		}
		if strings.ContainsAny(ent.Name, "/\x00") || ent.Name == "." || ent.Name == ".." {
			return fmt.Errorf("unsafe name %q in %s", ent.Name, rel)
		}
		path := filepath.Join(dest, ent.Name)
		switch ent.Type {
		case uint16(types.DT_DIR):
			if err := e.dir(r, ent.ID, path, childRel, stop); err != nil {
				return err
			}
		case uint16(types.DT_LNK):
			target, err := r.Readlink(ent.ID)
			if err != nil {
				return fmt.Errorf("%s: %w", childRel, err)
			}
			os.Remove(path)
			if err := os.Symlink(target, path); err != nil {
				return err
			}
		case uint16(types.DT_REG):
			first := e.first[ent.ID]
			if first == nil {
				first = &fileTarget{path: path}
				e.first[ent.ID] = first
			}
			select {
			case e.jobs <- fileJob{ent.ID, path, childRel, first}:
			case <-stop:
				return nil
			}
		default:
			// Devices, sockets, pipes: none belong in a root that is a host directory.
		}
	}
	return nil
}

const extractMask = 0o022

func (e *extractor) mkdir(r volumeReader, id uint64, path string, empty bool) error {
	f, err := r.OpenFileID(id)
	if err != nil {
		return err
	}
	mode := e.modeOf(f.Mode) | 0o700
	err = os.Mkdir(path, mode)
	if err != nil && !os.IsExist(err) {
		return err
	}
	if e.meta {
		if err := markDownload(path, e.quarantine); err != nil {
			return err
		}
		e.applyMeta(r, id, path, f.Mode, true)
	}
	if err != nil || mode&extractMask != 0 || e.meta {
		if empty {
			if e.meta {
				t := time.Unix(0, f.ModTime)
				defer os.Chtimes(path, t, t)
			}
			return os.Chmod(path, mode)
		}
		// Only the walker creates non-empty directories.
		e.dirs = append(e.dirs, dirMode{path, mode, f.ModTime})
	}
	return nil
}

func (e *extractor) unpack(r volumeReader, buf []byte, job fileJob) error {
	first := job.first
	if first == nil {
		return e.mkdir(r, job.id, job.path, true)
	}
	first.once.Do(func() {
		first.err = e.file(r, buf, job.id, first.path)
		if first.err == nil && e.afterWrite != nil {
			first.err = e.afterWrite(first.path)
		}
	})
	if first.err != nil {
		return fmt.Errorf("%s: %w", job.rel, first.err)
	}
	if job.path != first.path {
		if err := linkOrCopy(first.path, job.path); err != nil {
			return err
		}
		return markDownload(job.path, e.quarantine)
	}
	return nil
}

// Android may deny hard links to an app. A copy needs the complete file too.
func linkOrCopy(from, to string) error {
	err := os.Link(from, to)
	if err == nil {
		return nil
	}
	// A denied link may not have checked whether the destination exists.
	if removeErr := os.Remove(to); removeErr != nil && !os.IsNotExist(removeErr) {
		return removeErr
	}
	if os.IsExist(err) && os.Link(from, to) == nil {
		return nil
	}
	return copyFile(from, to)
}

func (e *extractor) file(r volumeReader, buf []byte, id uint64, path string) error {
	f, err := r.OpenFileID(id)
	if err != nil {
		return err
	}
	mode := e.modeOf(f.Mode) | 0o600
	out, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, mode)
	existing := os.IsExist(err)
	if existing {
		out, err = os.OpenFile(path, os.O_WRONLY|os.O_TRUNC, 0)
	}
	if err != nil {
		return err
	}
	for off := int64(0); off < f.Size; {
		n := min(int64(len(buf)), f.Size-off)
		got, err := f.ReadAt(buf[:n], off)
		if err != nil && err != io.EOF {
			out.Close()
			return err
		}
		if int64(got) != n {
			out.Close()
			return io.ErrUnexpectedEOF
		}
		if _, err := out.Write(buf[:n]); err != nil {
			out.Close()
			return err
		}
		off += n
		e.bytes.Add(n)
	}
	special := os.ModeSetuid | os.ModeSetgid | os.ModeSticky
	if existing || mode&extractMask != 0 || mode&special != 0 {
		if err := out.Chmod(mode); err != nil {
			out.Close()
			return err
		}
	}
	if err := out.Close(); err != nil {
		return err
	}
	if e.meta {
		if err := markDownload(path, e.quarantine); err != nil {
			return err
		}
		e.applyMeta(r, id, path, f.Mode, false)
		t := time.Unix(0, f.ModTime)
		os.Chtimes(path, t, t)
	}
	if mode&(fs.ModeSetuid|fs.ModeSetgid) != 0 {
		var owner [8]byte
		binary.LittleEndian.PutUint32(owner[0:4], f.UID)
		binary.LittleEndian.PutUint32(owner[4:8], f.GID)
		if err := unix.Setxattr(path, "user.idroid.owner", owner[:], 0); err != nil {
			return fmt.Errorf("set set-id owner xattr %s: %w", path, err)
		}
	}
	e.files.Add(1)
	return nil
}

// applyMeta gives an unpacked file or folder its extended attributes (as ikernel keeps a
// guest's: user.NAME) and, where the host's mode has more bits than the guest's, the guest's
// in user.idroid.mode (darwin.cpp set_guest_mode).
func (e *extractor) applyMeta(r volumeReader, id uint64, path string, m fs.FileMode, dir bool) {
	if mr, ok := r.(metaReader); ok {
		if list, err := mr.Xattrs(id, hfsMaxAttr); err == nil {
			for _, x := range list {
				if e.quarantine != nil && x.Name == "com.apple.quarantine" {
					continue
				}
				err := unix.Setxattr(path, "user."+x.Name, x.Value, 0)
				if err == unix.E2BIG || err == unix.ENOSPC || err == unix.ERANGE {
					e.dropped.Add(1)
				}
			}
		}
	}
	guest := uint32(m.Perm())
	host := guest | 0o600
	if dir {
		host |= 0o700
	}
	if host != guest {
		var b [2]byte
		binary.LittleEndian.PutUint16(b[:], uint16(guest))
		unix.Setxattr(path, "user.idroid.mode", b[:], 0)
	}
}

// finish restores deferred directory modes, children before parents.
func (e *extractor) finish() error {
	for i := len(e.dirs) - 1; i >= 0; i-- {
		if err := os.Chmod(e.dirs[i].path, e.dirs[i].mode); err != nil {
			return err
		}
		if e.meta {
			t := time.Unix(0, e.dirs[i].mtime)
			os.Chtimes(e.dirs[i].path, t, t)
		}
	}
	return nil
}

// modeOf is the mode an entry is unpacked with: the firmware's keeps its set-ID bits (ikernel
// applies XNU's set-ID exec rules to them); a disk image's (meta) does not, its volume being
// mounted nosuid.
func (e *extractor) modeOf(m fs.FileMode) fs.FileMode {
	mode := unixMode(m)
	if e.meta {
		mode &^= fs.ModeSetuid | fs.ModeSetgid
	}
	return mode
}

// unixMode keeps the guest's permission and special bits. The host does not execute these
// Mach-O files, but ikernel reads their mode/owner and emulates XNU's set-id exec rules.
func unixMode(m fs.FileMode) fs.FileMode {
	return m.Perm() | (m & (fs.ModeSetuid | fs.ModeSetgid | fs.ModeSticky))
}

func extractCmd(args []string) error {
	if len(args) < 2 {
		usage()
	}
	img, err := openImage(args[0])
	if err != nil {
		return err
	}
	defer img.Close()
	from := ""
	if len(args) > 2 {
		from = args[2]
	}
	return extract(img, from, args[1], extractOptions{}, func(files, bytes int64) {
		fmt.Printf("progress %d files %d bytes\n", files, bytes)
	})
}

func decryptCmd(args []string) error {
	if len(args) != 2 {
		usage()
	}
	f, err := os.Open(args[0])
	if err != nil {
		return err
	}
	info, err := f.Stat()
	if err != nil {
		return err
	}
	key, err := archiveKey(f, info.Size(), args[0]+".key")
	f.Close()
	if err != nil {
		return err
	}
	return aea.Decrypt(args[0], args[1], key)
}

func copyFile(from, to string) error {
	in, err := os.Open(from)
	if err != nil {
		return err
	}
	defer in.Close()
	info, err := in.Stat()
	if err != nil {
		return err
	}
	mode := unixMode(info.Mode())
	out, err := os.OpenFile(to, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, mode|0o600)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		out.Close()
		return err
	}
	if err := out.Close(); err != nil {
		return err
	}
	return os.Chmod(to, mode)
}
