// SPDX-License-Identifier: GPL-3.0-or-later

// Reuse the host test's IPC/VM stubs, then exercise the real lookup's lifetime
// contract while another thread removes its last mapping and collects entries.
#define main existing_memobjtest_main
#include "memobjtest.cpp"
#undef main
#ifndef MEMOBJ_SNAPSHOT_SOURCE
#define MEMOBJ_SNAPSHOT_SOURCE "../../kernel/memobj.cpp"
#endif
#include MEMOBJ_SNAPSHOT_SOURCE

int main() {
  const char* base = getenv("TMPDIR");
  if (!base || !*base) base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[256];
  snprintf(root, sizeof root, "%s/memobj-pin.XXXXXX", base);
  if (!mkdtemp(root)) fatal("make snapshot pin directory");
  snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/shm", root);
  shm::init();
  memobj::init();
  constexpr uint64_t src = 0x402000000ull, dst = 0x402100000ull, len = 128 * 1024;
  for (bool split : {false, true}) {
    if (mmap(reinterpret_cast<void*>(src), len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("map snapshot pin source");
    memset(reinterpret_cast<void*>(src), 0x69, len);
    uint64_t size = len, root_id = 0;
    uint32_t port = 0;
    if (memobj::make_entry(&size, src, PROT_READ | 0x200000u, 0, &port) ||
        ipc::kobject_of(port, &root_id) != mig::Kobj::kMemEntry)
      fatal("create snapshot pin source");
    ipc::port_deallocate(port);
    if (split) memobj::on_protect(src + len / 2, len / 2, PROT_READ);
    int replacement = 0;
    {
      memobj::SnapshotBacking snap{};
      if (!memobj::find_local_snapshot(src, len, &snap)) fatal("find snapshot before unmap");
      // Force the entire old lookup-to-retain window, with no scheduler timing guess.
      pthread_t worker;
      if (pthread_create(&worker, nullptr, +[](void* arg) -> void* {
            vm::release(src, len);
            memobj::collect_unlocked();
            int fd = memobj::new_backing(len, static_cast<int*>(arg), true);
            const uint8_t byte = 0xa7;
            if (fd < 0 || pwrite(fd, &byte, 1, 0) != 1) fatal("create replacement snapshot");
            close(fd);
            return nullptr;
          }, &replacement)) fatal("start snapshot unmapper");
      pthread_join(worker, nullptr);

      bool immutable = false;
      const bool retained = memobj::retain(snap.entry_id, &immutable);
      int fd = retained ? memobj::fd_for(snap.entry_id, true) : -1;
      uint8_t byte = 0;
      const bool original = fd >= 0 && pread(fd, &byte, 1, snap.file_off) == 1 && byte == 0x69;
      if (fd >= 0) close(fd);
      char label[128];
      snprintf(label, sizeof label, "%s lookup pins original bytes across unmap and collection",
               split ? "split" : "single");
      check(retained && immutable && original && replacement != static_cast<int>(root_id), label);

      int view = memobj::new_view(snap.entry_id, snap.file_off, len, 1);
      uint64_t mapped = dst;
      const bool mapped_ok = view > 0 && !memobj::map_entry(view, &mapped, len, 0, 0, 0, true, PROT_READ);
      snprintf(label, sizeof label, "%s lookup transfers the original snapshot to a view",
               split ? "split" : "single");
      check(mapped_ok && *reinterpret_cast<const uint8_t*>(dst) == 0x69, label);
      vm::release(dst, len);
      if (view > 0) memobj::port_gone(view);
      if (retained) memobj::port_gone(snap.entry_id);
    }
    memobj::collect_unlocked();
    bool released = false;
    {
      shm::Hold guard(memobj::g->lock);
      released = !memobj::g->entries[root_id].used;
    }
    check(released, split ? "split lookup releases its pin at scope exit"
                          : "single lookup releases its pin at scope exit");
    memobj::port_gone(replacement);
    memobj::collect_unlocked();
  }
  cleanup_dir(path::g_shm_dir);
  if (rmdir(root)) fatal("remove snapshot pin directory");
  printf("memobjsnapshotpintest: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
