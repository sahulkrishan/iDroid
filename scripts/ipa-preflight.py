# SPDX-License-Identifier: GPL-3.0-or-later
from collections import deque
import os
import plistlib
import posixpath
import shutil
import stat
import struct
import sys
import xml.parsers.expat
import zipfile
import zlib

# Mach-O interface values and layouts from the SDK headers mach/machine.h
# (CPU types), mach-o/fat.h (fat_header, fat_arch) and mach-o/loader.h
# (mach_header_64, load_command and encryption_info_command[_64]).
ARM64 = 0x0100000C
MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
LC_ENCRYPTION_INFO = 0x21
LC_ENCRYPTION_INFO_64 = 0x2C


def fail(message, code=1):
    print("error: " + message, file=sys.stderr)
    sys.exit(code)


def is_directory(info):
    return info.is_dir() and not stat.S_ISLNK(info.external_attr >> 16)


def resolve(archive, members, root, name):
    # Expand links before "..", as the staged filesystem does.
    parts = root.rstrip("/").split("/")
    base = len(parts)
    pending = deque(name.split("/"))
    links = 0
    while pending:
        part = pending.popleft()
        if part in ("", "."):
            continue
        if part == "..":
            if len(parts) == base:
                return None
            parts.pop()
            continue
        path = "/".join([*parts, part])
        info = members.get(path)
        if info is not None and stat.S_ISLNK(info.external_attr >> 16):
            links += 1
            if links > 40 or info.file_size > 4096:
                return None
            target = archive.read(info).decode("utf-8", errors="surrogateescape")
            if not target or posixpath.isabs(target):
                return None
            pending.extendleft(reversed(target.split("/")))
        else:
            if pending and not (
                info is not None and is_directory(info)
                or info is None and any(key.startswith(path + "/") for key in members)
            ):
                return None
            parts.append(part)
    return "/".join(parts)


def member(archive, members, root, name, code):
    path = resolve(archive, members, root, name)
    if path is None:
        fail(f"invalid link for {name}", code)
    info = members.get(path)
    if info is None or is_directory(info):
        fail(f"missing {path}", code)
    return info


def read_at(stream, offset, size, end):
    if offset + size > end:
        fail("truncated Mach-O executable")
    stream.seek(offset)
    data = stream.read(size)
    if len(data) != size:
        fail("truncated Mach-O executable")
    return data


def check_slice(stream, offset, size):
    end = offset + size
    header = read_at(stream, offset, 8, end)
    if struct.unpack("<II", header) != (MH_MAGIC_64, ARM64):
        fail("the executable has no 64-bit ARM code", 4)
    header = read_at(stream, offset + 8, 24, end)
    _, _, count, command_bytes = struct.unpack_from("<4I", header)
    offset += 32
    if command_bytes > end - offset or count > command_bytes // 8:
        fail("invalid Mach-O load command table")
    end = offset + command_bytes
    for _ in range(count):
        cmd, length = struct.unpack("<II", read_at(stream, offset, 8, end))
        if length < 8 or length > end - offset:
            fail("invalid Mach-O load command size")
        if cmd in (LC_ENCRYPTION_INFO, LC_ENCRYPTION_INFO_64):
            if length < (24 if cmd == LC_ENCRYPTION_INFO_64 else 20):
                fail("truncated encryption command")
            if struct.unpack("<I", read_at(stream, offset + 16, 4, end))[0]:
                fail("this app is encrypted. Use an unencrypted build from its developer.", 2)
        offset += length


def check_executable(stream, size):
    # Match the thin and universal formats handled by idroid-installd.
    magic, count = struct.unpack(">II", read_at(stream, 0, 8, size))
    if magic != FAT_MAGIC:
        check_slice(stream, 0, size)
        return
    if count > (size - 8) // 20 or count > 4096:
        fail("invalid universal binary architecture table")
    slices = []
    for i in range(count):
        cpu, _, start, length, _ = struct.unpack(">5I", read_at(stream, 8 + i * 20, 20, size))
        if cpu == ARM64:
            if start < 8 + count * 20 or start + length > size:
                fail("invalid arm64 slice range")
            slices.append((start, length))
    if not slices:
        fail("the executable has no 64-bit ARM code", 4)
    previous_end = 0
    for start, length in sorted(slices):
        if start < previous_end:
            fail("overlapping arm64 slices")
        check_slice(stream, start, length)
        previous_end = start + length


def payload(archive):
    # Index exactly what will be staged. AppleDouble metadata is not a second app.
    apps = set()
    members = {}
    for entry in archive.infolist():
        parts = [s for s in entry.filename.split("/") if s not in ("", ".")]
        if not parts or parts[0] != "Payload" or entry.filename.startswith("/"):
            continue
        if ".." in parts or "\\" in entry.filename:
            fail("invalid app member path")
        if len(parts) < 2 or any(s.startswith("._") for s in parts):
            continue
        if not parts[1].endswith(".app"):
            continue
        apps.add(parts[1])
        path = "/".join(parts)
        if path in members:
            if is_directory(entry) and is_directory(members[path]):
                continue
            fail(f"ambiguous app member: {path}")
        members[path] = entry
    if len(apps) != 1:
        fail("expected one .app directory in Payload/")
    # Never write through a link. Check both archive orders before staging.
    for path in members:
        parent = posixpath.dirname(path)
        while parent != "Payload":
            if parent in members and not is_directory(members[parent]):
                fail(f"app member below a non-directory: {path}")
            parent = posixpath.dirname(parent)
    return apps.pop(), members


def extract(archive, members, root, out):
    # Start in a fresh directory. Install leaf links last, so even a
    # case-insensitive host never follows one while creating regular files.
    os.mkdir(os.path.join(out, "Payload"))
    links = []
    for name, info in members.items():
        dest = os.path.join(out, name)
        if is_directory(info):
            os.makedirs(dest, exist_ok=True)
            continue
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        if stat.S_ISLNK(info.external_attr >> 16):
            if info.file_size <= 4096:
                links.append((name, dest, archive.read(info).decode("utf-8", errors="surrogateescape")))
            continue
        with archive.open(info) as src, open(dest, "xb") as dst:
            shutil.copyfileobj(src, dst)
        perm = (info.external_attr >> 16) & 0o777
        if perm:
            os.chmod(dest, perm)
    for name, dest, target in links:
        if os.path.isabs(target) or resolve(archive, members, root, name[len(root):]) is None:
            continue
        # Resolve against the complete index, including links not created yet.
        os.symlink(target, dest)


def preflight(archive, out=None):
    app, members = payload(archive)
    root = "Payload/" + app + "/"
    plist = member(archive, members, root, "Info.plist", 1)
    if plist.file_size > 16 * 1024 * 1024:
        fail("Info.plist is too large")
    info = plistlib.loads(archive.read(plist))
    if not isinstance(info, dict):
        fail("Info.plist is not a dictionary")
    exe = info.get("CFBundleExecutable")
    if not isinstance(exe, str) or exe in ("", ".", "..") or "/" in exe or "\x00" in exe:
        fail("missing or invalid CFBundleExecutable in Info.plist", 3)
    executable = member(archive, members, root, exe, 3)
    if not executable.file_size:
        fail("empty executable: " + exe, 3)
    with archive.open(executable) as stream:
        check_executable(stream, executable.file_size)
    bundle = info.get("CFBundleIdentifier")
    if not isinstance(bundle, str) or not bundle:
        fail("missing CFBundleIdentifier in Info.plist")
    version = info.get("CFBundleShortVersionString", info.get("CFBundleVersion", "?"))
    minimum = info.get("MinimumOSVersion", "?")
    if out is not None:
        extract(archive, members, root, out)
        print(app)
    print(f"preflight: {bundle} {version} [arm64] minos={minimum} cryptid=0", file=sys.stderr)


if __name__ == "__main__":
    try:
        with zipfile.ZipFile(sys.argv[1]) as archive:
            if len(sys.argv) == 4 and sys.argv[2] == "--extract":
                preflight(archive, sys.argv[3])
            else:
                preflight(archive)
    except (OSError, ValueError, EOFError, RuntimeError, zipfile.BadZipFile,
            plistlib.InvalidFileException, xml.parsers.expat.ExpatError, struct.error, zlib.error, OverflowError) as error:
        fail(f"cannot read IPA: {error}")
