# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the DNS daemon's startup path without Apple frameworks or real-time waits."""
from pathlib import Path
import subprocess
import tempfile
import unittest


def startup():
    source = (Path(__file__).resolve().parents[2] / "guest/dns/idroid-dns.c").read_text()
    boot = source[source.index("static int serve_queries(void);"):source.index("static void add_record(")]
    return r"""
#include <assert.h>
#include <stddef.h>
static int busy, attempts, published, listeners;
static void (*retry)(void *);
#define NSEC_PER_SEC 1000000000ull
static void schedule(unsigned long long delay, void (*f)(void *)) {
    assert(delay == 10 * NSEC_PER_SEC && !retry);
    retry = f;
}
#define dispatch_time(now, delay) (delay)
#define dispatch_after_f(when, queue, arg, func) schedule(when, func)
#define xpc_connection_t int
#define mach_listener(...) (++listeners)
#define xpc_connection_set_event_handler(...) ((void)0)
#define xpc_connection_resume(peer) assert((peer) == 1)
#define dispatch_main() return 0
#define main dns_main
""" + boot + r"""
#undef main
static int serve_queries(void) { return ++attempts > busy; }
static void publish_service(void) { assert(attempts > busy); ++published; }
int main(void) {
    for (busy = 0; busy <= 3; ++busy) {
        attempts = published = listeners = 0;
        assert(dns_main() == 0 && listeners == 1 && attempts == 1);
        for (int i = 0; i < busy; ++i) {
            assert(!published && retry);
            void (*next)(void *) = retry;
            retry = NULL;
            next(NULL);
        }
        assert(!retry && listeners == 1 && published == 1 && attempts == busy + 1);
    }
}
"""


class DnsStartTest(unittest.TestCase):
    def test_busy_port_then_release(self):
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "dns-start"
            subprocess.run(["cc", "-std=c11", "-x", "c", "-", "-o", exe],
                           input=startup(), text=True, check=True)
            subprocess.run([exe], cwd=folder, check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
