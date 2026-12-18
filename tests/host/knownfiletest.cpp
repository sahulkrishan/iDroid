// SPDX-License-Identifier: GPL-3.0-or-later
// Register inherited loader records without writing unchanged table pages.
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include "../../kernel/loader.cpp"

using namespace idroid::loader;

static void protect_table(int prot) {
  const auto page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
  const auto begin = reinterpret_cast<uintptr_t>(&g_known);
  const auto lo = (begin + page - 1) / page * page;
  const auto hi = (begin + sizeof g_known) / page * page;
  if (lo >= hi) {
    if (prot == PROT_READ) fprintf(stderr, "knownfiletest: no complete host page; skipping mprotect check\n");
    return;
  }
  if (mprotect(reinterpret_cast<void*>(lo), hi - lo, prot)) std::abort();
}

int main() {
  auto paths = [] {
    for (uint64_t i = 0; i < 16; ++i) register_file(1, i, "/inherited/path");
  };
  paths();
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    g_nknown = 0;
    protect_table(PROT_READ);
    paths();
    protect_table(PROT_READ | PROT_WRITE);
    assert(g_nknown == 16 && !strcmp(known_path(1, 15), "/inherited/path"));
    register_file(3, 99, "/over-capacity");
    assert(g_nknown == 16 && !known_path(3, 99));
    g_nknown = 0;
    register_file(1, 0, "/new");
    register_file(2, 1, "/inherited/path");
    assert(!strcmp(known_path(1, 0), "/new") && known_path(2, 1));
    assert(!known_path(1, 1) && !known_path(1, 2));
    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
  assert(g_nknown == 16 && !strcmp(known_path(1, 0), "/inherited/path"));
  puts("knownfiletest: all ok");
}
