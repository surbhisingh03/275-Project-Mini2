// F1/F13: the config file.
//
//   # line i that is host:port = PE i
//   192.168.0.103:25000
//   192.168.0.102:25000
//   heap_size = 64M
//   replication = on
//
// Every setting can be overridden with an environment variable PGAS_<KEY>
// (PGAS_ACK_MODE=async), so benchmarks can sweep values without editing files.
#include "internal.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *KEYS[] = {"heap_size", "replication", "ack_mode", "max_inflight", "heartbeat_ms",
                             "suspect_timeout_ms", "rpc_timeout_ms", "chunk_size", "startup_timeout_ms",
                             "op_timeout_ms", "async_queue", "trace"};

static std::string trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

static bool parse_size(const std::string &s, size_t *out) {
    char *end;
    unsigned long long v = strtoull(s.c_str(), &end, 10);
    if (end == s.c_str()) return false;
    std::string unit = trim(end);
    if (unit == "K" || unit == "k" || unit == "KB") v <<= 10;
    else if (unit == "M" || unit == "m" || unit == "MB") v <<= 20;
    else if (unit == "G" || unit == "g" || unit == "GB") v <<= 30;
    else if (!unit.empty()) return false;
    *out = v;
    return true;
}

static bool parse_int(const std::string &s, int lo, int hi, int *out) {
    char *end;
    long v = strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || *end || v < lo || v > hi) return false;
    *out = (int)v;
    return true;
}

// "" if ok, else why not
static std::string set_key(Config &c, const std::string &k, const std::string &v) {
    size_t sz;
    if (k == "heap_size") {
        if (!parse_size(v, &sz) || sz < 4096) return "heap_size must be a size like 64M (at least 4K)";
        c.heap_size = sz;
    } else if (k == "chunk_size") {
        if (!parse_size(v, &sz) || sz < 1024 || sz > (64u << 20)) return "chunk_size must be between 1K and 64M";
        c.chunk = sz;
    } else if (k == "replication") {
        if (v == "on") c.replication = true;
        else if (v == "off") c.replication = false;
        else return "replication must be on or off";
    } else if (k == "ack_mode") {
        if (v == "sync") c.sync = true;
        else if (v == "async") c.sync = false;
        else return "ack_mode must be sync or async";
    } else if (k == "max_inflight") {
        if (!parse_int(v, 1, 1 << 20, &c.max_inflight)) return "max_inflight must be a number >= 1";
    } else if (k == "heartbeat_ms") {
        if (!parse_int(v, 1, 600000, &c.heartbeat_ms)) return "heartbeat_ms must be a number of milliseconds";
    } else if (k == "suspect_timeout_ms") {
        if (!parse_int(v, 1, 600000, &c.suspect_ms)) return "suspect_timeout_ms must be a number of milliseconds";
    } else if (k == "rpc_timeout_ms") {
        if (!parse_int(v, 1, 600000, &c.rpc_timeout_ms)) return "rpc_timeout_ms must be a number of milliseconds";
    } else if (k == "startup_timeout_ms") {
        if (!parse_int(v, 1, 3600000, &c.startup_ms)) return "startup_timeout_ms must be a number of milliseconds";
    } else if (k == "op_timeout_ms") {
        if (!parse_int(v, 1, 3600000, &c.op_timeout_ms)) return "op_timeout_ms must be a number of milliseconds";
    } else if (k == "async_queue") {
        if (!parse_int(v, 1, 1 << 24, &c.async_queue)) return "async_queue must be a number >= 1";
    } else if (k == "trace") {
        if (!parse_int(v, 0, 2, &c.trace)) return "trace must be 0, 1 or 2";
    } else {
        return "unknown setting '" + k + "'";
    }
    return "";
}

static int config_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int config_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "pgas_init: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    return PGAS_ERR_CONFIG;
}

int load_config(const char *path, Config &c) {
    FILE *f = fopen(path, "r");
    if (!f)
        return config_error("can't open the config file '%s' (pass a path to pgas_init, or set PGAS_CONFIG)", path);
    char buf[512];
    int lineno = 0;
    while (fgets(buf, sizeof buf, f)) {
        lineno++;
        std::string line = buf;
        size_t hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        line = trim(line);
        if (line.empty()) continue;

        size_t eq = line.find('=');
        if (eq != std::string::npos) {
            std::string why = set_key(c, trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
            if (!why.empty()) {
                fclose(f);
                return config_error("%s line %d: %s", path, lineno, why.c_str());
            }
            continue;
        }
        // host:port, 1.2.3.4:port or [ipv6]:port
        size_t colon = line.rfind(':');
        std::string host = colon == std::string::npos ? "" : line.substr(0, colon);
        int port = 0;
        if (colon != std::string::npos && !parse_int(line.substr(colon + 1), 1025, 65535, &port)) port = 0;
        if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
        if (host.empty() || !port) {
            fclose(f);
            return config_error("%s line %d: expected host:port (port 1025-65535) or key = value, got '%s'", path,
                                lineno, line.c_str());
        }
        c.host.push_back(host);
        c.port.push_back(port);
    }
    fclose(f);
    if (c.host.empty()) return config_error("%s: no PEs listed (one host:port line per PE)", path);
    if ((int)c.host.size() > MAX_PES) return config_error("%s: too many PEs, the limit is 64", path);

    // environment overrides: PGAS_HEAP_SIZE, PGAS_ACK_MODE, ...
    for (const char *k : KEYS) {
        std::string env = "PGAS_";
        for (const char *p = k; *p; p++) env += (char)toupper(*p);
        const char *v = getenv(env.c_str());
        if (!v) continue;
        std::string why = set_key(c, k, v);
        if (!why.empty()) return config_error("environment %s: %s", env.c_str(), why.c_str());
    }
    if (c.suspect_ms <= c.heartbeat_ms)
        fprintf(stderr, "pgas_init: warning: suspect_timeout_ms (%d) should be a few heartbeats (heartbeat_ms %d)\n",
                c.suspect_ms, c.heartbeat_ms);
    return PGAS_OK;
}

// numeric forms of every address of this machine
static std::vector<std::string> local_addresses() {
    std::vector<std::string> out = {"127.0.0.1", "::1"};
    struct ifaddrs *ifs;
    if (getifaddrs(&ifs) != 0) return out;
    for (struct ifaddrs *i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || (i->ifa_addr->sa_family != AF_INET && i->ifa_addr->sa_family != AF_INET6)) continue;
        char h[NI_MAXHOST];
        socklen_t len = i->ifa_addr->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
        if (getnameinfo(i->ifa_addr, len, h, sizeof h, NULL, 0, NI_NUMERICHOST) == 0) out.push_back(h);
    }
    freeifaddrs(ifs);
    return out;
}

static bool is_local(const std::string &host, const std::vector<std::string> &mine) {
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host.c_str(), NULL, &hints, &res) != 0) return false;
    bool found = false;
    for (struct addrinfo *a = res; a && !found; a = a->ai_next) {
        char h[NI_MAXHOST];
        if (getnameinfo(a->ai_addr, a->ai_addrlen, h, sizeof h, NULL, 0, NI_NUMERICHOST) != 0) continue;
        for (auto &m : mine)
            if (m == h) found = true;
    }
    freeaddrinfo(res);
    return found;
}

// Our PE number: $PGAS_PE, or the only config line that is this machine
int pick_rank(const Config &c, int *me) {
    std::vector<std::string> mine = local_addresses();
    int n = c.host.size();
    const char *env = getenv("PGAS_PE");
    if (env) {
        int pe;
        if (!parse_int(env, 0, n - 1, &pe)) {
            fprintf(stderr, "pgas_init: PGAS_PE=%s, but the config lists %d PEs (0..%d)\n", env, n, n - 1);
            return PGAS_ERR_CONFIG;
        }
        if (!is_local(c.host[pe], mine)) {
            fprintf(stderr,
                    "pgas_init: PGAS_PE=%d is %s in the config, which is not an address of this machine. "
                    "Wrong PE number? (each PE number must run on its own line's machine)\n",
                    pe, c.host[pe].c_str());
            return PGAS_ERR_DUP_RANK;
        }
        *me = pe;
        return PGAS_OK;
    }
    std::vector<int> match;
    for (int pe = 0; pe < n; pe++)
        if (is_local(c.host[pe], mine)) match.push_back(pe);
    if (match.size() == 1) {
        *me = match[0];
        return PGAS_OK;
    }
    if (match.empty())
        fprintf(stderr, "pgas_init: none of the config's hosts is an address of this machine. "
                        "Check the IPs (ifconfig) or set PGAS_PE\n");
    else
        fprintf(stderr, "pgas_init: the config lists %zu PEs on this machine, set PGAS_PE to say which one we are\n",
                match.size());
    return PGAS_ERR_CONFIG;
}
