// P2: one hop vs two hops. Plain TCP, no library, to compare against.
//   relay echo PORT                 answers every message (the "B" side)
//   relay relay PORT HOST PORT2     passes messages on to HOST:PORT2 (a cache-style server)
//   relay client HOST PORT NAME     sends 8 B - 1 MB messages, prints CSV lines
// client -> echo is the raw one-hop lower bound; client -> relay -> echo is
// what a server in the middle (like a cache) costs. Compare with bench latency.
#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <netdb.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

double now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

bool send_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        ssize_t k = send(fd, p, n, 0);
        if (k <= 0) return false;
        p += k;
        n -= k;
    }
    return true;
}

bool recv_all(int fd, char *p, size_t n) {
    while (n > 0) {
        ssize_t k = recv(fd, p, n, 0);
        if (k <= 0) return false;
        p += k;
        n -= k;
    }
    return true;
}

// a message is a 4 byte length and then the data
bool send_msg(int fd, const std::vector<char> &v) {
    std::vector<char> out(4 + v.size());
    uint32_t n = v.size();
    memcpy(out.data(), &n, 4);
    if (n) memcpy(out.data() + 4, v.data(), n);
    return send_all(fd, out.data(), out.size());
}

bool recv_msg(int fd, std::vector<char> &v) {
    uint32_t n;
    if (!recv_all(fd, (char *)&n, 4) || n > (64u << 20)) return false;
    v.resize(n);
    return recv_all(fd, v.data(), n);
}

void no_delay(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

int accept_one(int port) {
    int lfd = socket(AF_INET6, SOCK_STREAM, 0), one = 1, zero = 0;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(lfd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);    // IPv4 too
    struct sockaddr_in6 a;
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_any;
    a.sin6_port = htons(port);
    if (bind(lfd, (struct sockaddr *)&a, sizeof a) < 0 || listen(lfd, 1) < 0) {
        perror("listen");
        exit(1);
    }
    int fd = accept(lfd, NULL, NULL);
    no_delay(fd);
    return fd;
}

int connect_to(const char *host, const char *port) {
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res)) {
        fprintf(stderr, "can't resolve %s\n", host);
        exit(1);
    }
    for (int i = 0; i < 100; i++) {
        int fd = socket(res->ai_family, SOCK_STREAM, 0);
        if (connect(fd, res->ai_addr, res->ai_addrlen) == 0) {
            no_delay(fd);
            return fd;
        }
        close(fd);
        usleep(50000);
    }
    fprintf(stderr, "can't connect to %s:%s\n", host, port);
    exit(1);
}

int main(int argc, char **argv) {
    std::string mode = argc > 2 ? argv[1] : "";
    std::vector<char> msg, ack;

    if (mode == "echo") {
        int fd = accept_one(atoi(argv[2]));
        while (recv_msg(fd, msg) && send_msg(fd, ack)) {}
    } else if (mode == "relay" && argc == 5) {
        int out = connect_to(argv[3], argv[4]);
        int in = accept_one(atoi(argv[2]));
        while (recv_msg(in, msg) && send_msg(out, msg) && recv_msg(out, ack) && send_msg(in, ack)) {}
    } else if (mode == "client" && argc == 5) {
        int fd = connect_to(argv[2], argv[3]);
        for (int run = 0; run < 3; run++) {
            for (int size : {8, 64, 512, 4096, 32768, 262144, 1048576}) {
                int iters = size > 100000 ? 100 : 1000;
                std::vector<char> data(size, 1);
                std::vector<double> t;
                for (int i = 0; i < iters; i++) {
                    double start = now();
                    if (!send_msg(fd, data) || !recv_msg(fd, ack)) return 1;
                    t.push_back(now() - start);
                }
                std::sort(t.begin(), t.end());
                printf("P2,%s,%d,p50_us,%.3f\n", argv[4], size, t[t.size() / 2] * 1e6);
                printf("P2,%s,%d,p99_us,%.3f\n", argv[4], size, t[t.size() * 99 / 100] * 1e6);
                fflush(stdout);
            }
        }
    } else {
        fprintf(stderr, "usage: relay echo PORT | relay relay PORT HOST PORT2 | relay client HOST PORT NAME\n");
        return 1;
    }
    return 0;
}
