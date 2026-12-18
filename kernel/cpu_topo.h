// SPDX-License-Identifier: GPL-3.0-or-later

// Host big.LITTLE CPU topology detection for the hw.perflevel* sysctls.
// Initialized once in main() before launchd forks so all guest processes inherit the
// parsed cluster counts without re-reading sysfs.
#pragma once

#include <dirent.h>
#include <sched.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "log.h"

namespace idroid::cpu_topo {

struct Info {
  int total = 1;
  int p_cpus = 1;
  int e_cpus = 0;
  bool heterogeneous = false;
  cpu_set_t all_mask;
  cpu_set_t p_mask;
  cpu_set_t e_mask;
};

struct Policy {
  long max_khz;
  cpu_set_t mask;
  int count;
};

struct RawPolicy {
  long cpuinfo_khz;
  long scaling_khz;
  cpu_set_t mask;
  int count;
};

inline int clamp_cpu_set(int ncpu, const cpu_set_t& src, cpu_set_t* dst) {
  CPU_ZERO(dst);
  int count = 0;
  for (int c = 0; c < ncpu && c < CPU_SETSIZE; ++c) {
    if (CPU_ISSET(c, &src)) {
      CPU_SET(c, dst);
      ++count;
    }
  }
  return count;
}

// Picks one uniform frequency source across in-range policies so a thermally capped
// scaling_max_freq on one cluster is never mixed with cpuinfo_max_freq on another,
// and out-of-range (>= ncpu) policies cannot skew source selection.
inline int resolve_policy_freqs(int ncpu, const RawPolicy* raw, int nraw, Policy* out, int cap) {
  if (!raw || !out || nraw <= 0 || cap <= 0) return 0;
  if (ncpu < 1) ncpu = 1;
  if (ncpu > CPU_SETSIZE) ncpu = CPU_SETSIZE;
  int n_cpuinfo = 0, n_scaling = 0;
  for (int i = 0; i < nraw; ++i) {
    cpu_set_t in_range;
    if (clamp_cpu_set(ncpu, raw[i].mask, &in_range) <= 0) continue;
    if (raw[i].cpuinfo_khz > 0) ++n_cpuinfo;
    if (raw[i].scaling_khz > 0) ++n_scaling;
  }
  const bool use_cpuinfo = (n_cpuinfo > 0 && n_cpuinfo >= n_scaling);
  int npol = 0;
  for (int i = 0; i < nraw && npol < cap; ++i) {
    cpu_set_t in_range;
    const int count = clamp_cpu_set(ncpu, raw[i].mask, &in_range);
    if (count <= 0) continue;
    const long khz = use_cpuinfo ? raw[i].cpuinfo_khz : raw[i].scaling_khz;
    if (khz <= 0) continue;
    out[npol].max_khz = khz;
    out[npol].mask = in_range;
    out[npol].count = count;
    ++npol;
  }
  return npol;
}

inline Info g_info;
inline bool g_initialized = false;

inline void parse_cpu_list(const char* s, cpu_set_t* out, int* count) {
  const char* p = s;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\n' || *p == '\r') ++p;
    if (!*p) break;
    char* end = nullptr;
    long a = strtol(p, &end, 10);
    if (end == p) break;
    p = end;
    long b = a;
    if (*p == '-') {
      b = strtol(p + 1, &end, 10);
      if (end > p + 1) p = end;
    }
    for (long c = a; c <= b && c >= 0 && c < CPU_SETSIZE; ++c) {
      if (!CPU_ISSET(static_cast<int>(c), out)) {
        CPU_SET(static_cast<int>(c), out);
        ++(*count);
      }
    }
  }
}

inline Info classify(int ncpu, const Policy* policies, int npol, const cpu_set_t* online = nullptr) {
  if (ncpu < 1) ncpu = 1;
  if (ncpu > CPU_SETSIZE) ncpu = CPU_SETSIZE;

  Info out{};
  out.total = ncpu;
  out.p_cpus = ncpu;
  out.e_cpus = 0;
  out.heterogeneous = false;
  CPU_ZERO(&out.all_mask);
  CPU_ZERO(&out.p_mask);
  CPU_ZERO(&out.e_mask);
  for (int i = 0; i < ncpu; ++i) CPU_SET(i, &out.all_mask);

  if (!policies || npol <= 0) return out;

  const bool have_online = online && CPU_COUNT(online) > 0;

  auto has_in_range_cpu = [ncpu](const cpu_set_t& m) {
    for (int c = 0; c < ncpu; ++c) {
      if (CPU_ISSET(c, &m)) return true;
    }
    return false;
  };

  int valid = 0;
  long min_khz = 0, max_khz = 0;
  for (int i = 0; i < npol; ++i) {
    if (policies[i].max_khz <= 0 || !has_in_range_cpu(policies[i].mask)) continue;
    if (min_khz == 0 || policies[i].max_khz < min_khz) min_khz = policies[i].max_khz;
    if (policies[i].max_khz > max_khz) max_khz = policies[i].max_khz;
    ++valid;
  }

  // Need at least two distinct frequency clusters separated by at least 10% (inclusive).
  if (valid < 2 ||
      static_cast<uint64_t>(max_khz - min_khz) * 10 < static_cast<uint64_t>(min_khz)) {
    return out;
  }

  // A partial or overlapping read (a policy that vanished, related_cpus listing a CPU
  // twice) must not produce totals that disagree with the masks: count from the masks,
  // and abandon the split entirely if any CPU is claimed by two policies.
  cpu_set_t seen;
  CPU_ZERO(&seen);
  bool overlap = false;
  for (int i = 0; i < npol; ++i) {
    if (policies[i].max_khz <= 0 || !has_in_range_cpu(policies[i].mask)) continue;
    // Lowest-frequency cluster(s) (within 5% of min_khz, inclusive) are efficiency cores;
    // all faster clusters are performance cores.
    bool is_e =
        static_cast<uint64_t>(policies[i].max_khz - min_khz) * 20 <= static_cast<uint64_t>(min_khz);
    for (int c = 0; c < ncpu; ++c) {
      if (!CPU_ISSET(c, &policies[i].mask)) continue;
      if (CPU_ISSET(c, &seen)) overlap = true;
      CPU_SET(c, &seen);
      if (is_e)
        CPU_SET(c, &out.e_mask);
      else
        CPU_SET(c, &out.p_mask);
    }
  }

  // Require every online CPU to be covered by a policy. Hotplugged-offline CPUs whose
  // policy vanished from sysfs go into p_mask (never e_mask, so E-core pinning only
  // targets verified efficiency cores) so one offline core does not collapse the split.
  bool all_online_covered = true;
  bool seen_p = false, seen_e = false;
  for (int c = 0; c < ncpu; ++c) {
    if (CPU_ISSET(c, &seen)) {
      if (CPU_ISSET(c, &out.p_mask)) seen_p = true;
      if (CPU_ISSET(c, &out.e_mask)) seen_e = true;
      continue;
    }
    if (!have_online || CPU_ISSET(c, online)) {
      all_online_covered = false;
      break;
    }
    CPU_SET(c, &out.p_mask);
  }

  const int pc = CPU_COUNT(&out.p_mask), ec = CPU_COUNT(&out.e_mask);
  if (!overlap && all_online_covered && seen_p && seen_e && pc + ec == ncpu) {
    out.p_cpus = pc;
    out.e_cpus = ec;
    out.heterogeneous = true;
  } else {
    CPU_ZERO(&out.p_mask);
    CPU_ZERO(&out.e_mask);
  }
  return out;
}

inline void init() {
  if (g_initialized) return;
  g_initialized = true;

  int ncpu = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF));
  if (ncpu < 1) ncpu = 1;
  if (ncpu > CPU_SETSIZE) ncpu = CPU_SETSIZE;

  // Read currently online CPUs to tolerate hotplugged-offline cores without narrowing
  // hardware masks to the startup process's Cpus_allowed_list.
  cpu_set_t online_mask;
  CPU_ZERO(&online_mask);
  int online_count = 0;
  if (FILE* f = fopen("/sys/devices/system/cpu/online", "r")) {
    char buf[256];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    parse_cpu_list(buf, &online_mask, &online_count);
  }

  // Read cpufreq policy max frequencies from cpuinfo_max_freq for all policies first;
  // only fall back uniformly to scaling_max_freq if cpuinfo_max_freq is unavailable.
  auto read_policy_khz = [](const char* pol_name, const char* file) -> long {
    char path[320];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/%.63s/%s", pol_name, file);
    long khz = 0;
    if (FILE* f = fopen(path, "r")) {
      if (fscanf(f, "%ld", &khz) != 1) khz = 0;
      fclose(f);
    }
    return khz > 0 ? khz : 0;
  };

  RawPolicy raw[16]{};
  char pol_names[16][64]{};
  int nraw = 0;
  bool all_have_cpuinfo = true;

  DIR* dir = opendir("/sys/devices/system/cpu/cpufreq");
  if (dir) {
    while (dirent* e = readdir(dir)) {
      if (strncmp(e->d_name, "policy", 6) != 0 || nraw >= 16) continue;
      const size_t name_len = strlen(e->d_name);
      if (name_len >= sizeof pol_names[0]) continue;
      char path[320], buf[256];
      snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/%s/related_cpus", e->d_name);
      FILE* f = fopen(path, "r");
      if (!f) {
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/%s/affected_cpus", e->d_name);
        f = fopen(path, "r");
      }
      if (!f) continue;
      size_t n = fread(buf, 1, sizeof buf - 1, f);
      fclose(f);
      buf[n] = '\0';

      cpu_set_t parsed;
      CPU_ZERO(&parsed);
      int parsed_count = 0;
      parse_cpu_list(buf, &parsed, &parsed_count);

      RawPolicy& rp = raw[nraw];
      rp.count = clamp_cpu_set(ncpu, parsed, &rp.mask);
      if (rp.count <= 0) continue;

      memcpy(pol_names[nraw], e->d_name, name_len + 1);
      rp.cpuinfo_khz = read_policy_khz(pol_names[nraw], "cpuinfo_max_freq");
      rp.scaling_khz = 0;
      if (rp.cpuinfo_khz <= 0) all_have_cpuinfo = false;
      ++nraw;
    }
    closedir(dir);
  }
  if (!all_have_cpuinfo) {
    for (int i = 0; i < nraw; ++i)
      raw[i].scaling_khz = read_policy_khz(pol_names[i], "scaling_max_freq");
  }

  Policy policies[16]{};
  const int npol = resolve_policy_freqs(ncpu, raw, nraw, policies, 16);

  g_info = classify(ncpu, policies, npol, online_count > 0 ? &online_mask : nullptr);
  if (g_info.heterogeneous) {
    logf("ikernel: cpu_topo: %d CPUs (%d P, %d E)", g_info.total, g_info.p_cpus, g_info.e_cpus);
  } else {
    logf("ikernel: cpu_topo: %d CPUs (homogeneous)", g_info.total);
  }
}

inline const Info& info() {
  if (!g_initialized) init();
  return g_info;
}

// Maximum thread parallelism for BSDTHREAD_CTL_QOS_MAX_PARALLELISM (cmd 0x800).
// Matches XNU's bsdthread_get_max_parallelism: qos is THREAD_QOS_* (0 for
// REALTIME, 1..6 otherwise); flags bits are COUNT_LOGICAL (0x1), REALTIME (0x2),
// and CLUSTER_SHARED_RSRC (0x4, unsupported without cluster-shared units).
// Returns >= 1 on success, -1 for EINVAL, or -2 for ENOTSUP.
inline int qos_max_parallelism(const Info& t, uint64_t qos, uint64_t flags) {
  constexpr uint64_t kCountLogical = 0x1;
  constexpr uint64_t kRealtime = 0x2;
  constexpr uint64_t kClusterShared = 0x4;
  if (flags & ~(kCountLogical | kRealtime | kClusterShared)) return -1;
  if (flags & kClusterShared) return -2;
  if (flags & kRealtime) {
    if (qos != 0) return -1;
    return t.heterogeneous ? t.p_cpus : t.total;
  }
  if (qos < 1 || qos > 6) return -1;
  if (t.heterogeneous && qos <= 2) return t.e_cpus;
  return t.total;
}

// Commpage cluster count (_COMM_PAGE_CPU_CLUSTERS) and logical CPU -> cluster ID map
// (_COMM_PAGE_CPU_TO_CLUSTER, 256-byte table). Cluster 0 is efficiency cores (or the
// single cluster on homogeneous hosts); cluster 1 is performance cores.
inline uint8_t cluster_count(const Info& t) { return t.heterogeneous ? 2 : 1; }

inline void fill_cpu_to_cluster(const Info& t, uint8_t* table, size_t len) {
  if (!table || len == 0) return;
  memset(table, 0, len);
  if (!t.heterogeneous) return;
  const size_t total = t.total > 0 ? static_cast<size_t>(t.total) : 0;
  const size_t limit = total < len ? total : len;
  for (size_t c = 0; c < limit && c < static_cast<size_t>(CPU_SETSIZE); ++c) {
    table[c] = CPU_ISSET(static_cast<int>(c), &t.p_mask) ? 1 : 0;
  }
}

}  // namespace idroid::cpu_topo
