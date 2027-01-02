# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the daemon's UDP replies with a counting Android resolver substitute."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class LocalhostTest(unittest.TestCase):
    @unittest.skipUnless(sys.platform == "darwin", "requires XPC and CoreFoundation")
    def test_xpc_independent_families_and_escaped_label(self):
        # Keep the production XPC handler. Substitute the Android resolver and
        # capture its asynchronous result without publishing a Mach service.
        code = r"""
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <sys/sysctl.h>
#include <xpc/xpc.h>
static int calls[2];
static dispatch_semaphore_t ready[2], allow_aaaa;
static xpc_object_t results[2];
static int lookup(const char *key, void *out, size_t *len, void *name, size_t n) {
    int v6 = !strcmp(key, "net.idroid.resolve6");
    assert(v6 || !strcmp(key, "net.idroid.resolve4"));
    ++calls[v6];
    if (v6 && n == 7 && !memcmp(name, "v6.test", n)) {
        // The A result must reach the client even while this lookup blocks.
        assert(!dispatch_semaphore_wait(allow_aaaa, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)));
        assert(*len >= 16 && inet_pton(AF_INET6, "2001:db8::53", out) == 1);
        *len = 16;
        return 0;
    }
    errno = EINVAL;
    return -1;
}
static void capture(xpc_connection_t peer, xpc_object_t event) {
    xpc_object_t records = xpc_dictionary_get_value(event, "results");
    if (!records) return;
    assert(xpc_dictionary_get_uint64(event, "id") == 42);
    assert(xpc_array_get_count(records) == 1);
    xpc_object_t rr = xpc_array_get_value(records, 0);
    int type = xpc_dictionary_get_uint64(rr, "rtype");
    assert(type == 1 || type == 28);
    int i = type == 28;
    results[i] = xpc_retain(rr);
    dispatch_semaphore_signal(ready[i]);
}
#define sysctlbyname lookup
#define xpc_connection_send_message capture
#define main service_main
#include "idroid-dns.c"
#undef main
static void check(const char *host, bool local, bool v6_only) {
    calls[0] = calls[1] = 0;
    xpc_object_t peer = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t params = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(request, "command", "getaddrinfo");
    xpc_dictionary_set_uint64(request, "id", 42);
    xpc_dictionary_set_string(params, "hostname", host);
    xpc_dictionary_set_value(request, "params", params);
    answer((xpc_connection_t)peer, request);
    for (size_t i = 0; i < 2; ++i) {
        assert(!dispatch_semaphore_wait(ready[i], dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
        if (v6_only && i == 0) dispatch_semaphore_signal(allow_aaaa);
        assert(calls[i] == !local);
        xpc_object_t rr = results[i];
        size_t len;
        const void *data = xpc_dictionary_get_data(rr, "rdata", &len);
        bool found = local || (i && v6_only);
        assert(xpc_dictionary_get_int64(rr, "error") == (found ? 0 : -65554));
        if (!found) assert(!len);
        else if (!i) assert(len == 4 && !memcmp(data, "\177\0\0\1", 4));
        else {
            struct in6_addr ip;
            assert(inet_pton(AF_INET6, local ? "::1" : "2001:db8::53", &ip) == 1);
            assert(len == 16 && !memcmp(data, &ip, 16));
        }
        xpc_release(rr);
    }
    xpc_release(params);
    xpc_release(request);
    xpc_release(peer);
}
int main(void) {
    ready[0] = dispatch_semaphore_create(0);
    ready[1] = dispatch_semaphore_create(0);
    allow_aaaa = dispatch_semaphore_create(0);
    check("app.LOCALHOST.", true, false);
    check("app\\.localhost", false, false);
    check("notlocalhost", false, false);
    check("v6.test", false, true);
    dispatch_release(allow_aaaa);
    dispatch_release(ready[0]);
    dispatch_release(ready[1]);
}
"""
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "dns-xpc"
            dns = Path(__file__).resolve().parents[2] / "guest/dns"
            subprocess.run(["cc", "-fblocks", "-I", dns, "-framework", "CoreFoundation",
                            "-framework", "SystemConfiguration", "-x", "c", "-", "-o", exe],
                           input=code, text=True, check=True)
            subprocess.run([exe], check=True, timeout=10)

    def test_loopback_and_label_boundaries(self):
        src = (Path(__file__).resolve().parents[2] / "guest/dns/idroid-dns.c").read_text()
        helpers = src[src.index("enum { kTypeA ="):src.index("static void answer(")]
        udp = src[src.index("enum { kDnsHeader ="):src.index("static int serve_queries(void) {")]
        code = r"""
#include <arpa/inet.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
static int calls;
static int lookup(const char *key, void *out, size_t *len, void *name, size_t n) {
    ++calls;
    if (!strcmp(key, "net.idroid.resolve6")) {
        assert(*len >= 16 && inet_pton(AF_INET6, "2001:db8::53", out) == 1);
        *len = !strcmp(name, "bad.test.") ? 15 : 16;
        return 0;
    }
    assert(!strcmp(key, "net.idroid.resolve4") && *len >= 4);
    if (!strcmp(name, "v6.test.")) {
        *len = 0;
        return 0;
    }
    uint32_t ip = htonl(0xc000020b);
    memcpy(out, &ip, 4);
    *len = 4;
    return 0;
}
static unsigned char response[512];
static size_t size;
#define sysctlbyname lookup
#define sendto(fd, buf, len, flags, addr, n) memcpy(response, buf, size = (len))
""" + helpers + udp + r"""
static void check(const char *labels, int type, const char *expected, int lookups) {
    struct Query q = {.len = 12};
    q.packet[5] = 1;
    memcpy(q.packet + q.len, labels, strlen(labels) + 1);
    q.len += strlen(labels) + 1;
    q.packet[q.len + 1] = type;
    q.packet[q.len + 3] = 1;
    q.len += 4;
    calls = size = 0;
    reply(&q);
    assert(calls == lookups && size >= q.len && !(response[3] & 15));
    assert(response[7] == (expected != NULL));
    if (!expected) { assert(size == q.len); return; }
    unsigned char ip[16];
    int len = type == 1 ? 4 : 16;
    assert(inet_pton(type == 1 ? AF_INET : AF_INET6, expected, ip) == 1);
    assert(size == q.len + 12 + len && response[q.len + 3] == type && response[q.len + 11] == len);
    assert(!memcmp(response + q.len + 12, ip, len));
}
int main(void) {
    assert(localhost_name("localhost", 9));
    const char escaped[] = "app\\.localhost";
    assert(!localhost_name(escaped, sizeof escaped - 1));
    check("\011LOCALHOST", 1, "127.0.0.1", 0);
    check("\003app\011localhost", 28, "::1", 0);
    check("\011localhost", 65, NULL, 0);
    check("\014notlocalhost", 1, "192.0.2.11", 1);
    check("\011localhost\007example", 28, "2001:db8::53", 1);
    check("\002v6\004test", 1, NULL, 1);
    check("\002v6\004test", 28, "2001:db8::53", 1);
    check("\003bad\004test", 28, NULL, 1);
}
"""
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "dns-localhost"
            subprocess.run(["cc", "-std=c11", "-x", "c", "-", "-o", exe],
                           input=code, text=True, check=True)
            subprocess.run([exe], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
