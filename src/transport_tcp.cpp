// TCP transport: one socket per pair of PEs and one progress thread that
// polls all of them.
#include "internal.h"

#include <deque>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

struct Peer {
    int fd = -1;
    std::atomic<bool> open{false};

    std::mutex mu;                  // protects the send side
    std::deque<std::string> out;
    size_t out_pos = 0;             // how much of out.front() is already sent

    Msg hdr;                        // receive side, progress thread only
    size_t hdr_got = 0;
    std::vector<char> body;
    size_t body_got = 0;
};

// first thing sent on a new connection, and the answer to it
struct Hello {
    uint32_t magic, version;
    uint32_t pe, n;
    uint64_t heap_size, key;
    uint32_t ok, rep_mode;
};

static Peer *peers = new Peer[MAX_PES];
static int wake_pipe[2];
static std::atomic<bool> stop{false};
static std::thread *progress;

// ---- startup ----

static void set_nonblocking(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }

// blocking send/recv of a full buffer, only used for the handshake
static bool send_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t k = send(fd, p, len, 0);
        if (k <= 0) return false;
        p += k;
        len -= k;
    }
    return true;
}

static bool recv_all(int fd, void *buf, size_t len) {
    char *p = (char *)buf;
    while (len > 0) {
        ssize_t k = recv(fd, p, len, 0);
        if (k <= 0) return false;
        p += k;
        len -= k;
    }
    return true;
}

static void set_recv_timeout(int fd, double sec) {
    if (sec < 0.1) sec = 0.1;
    struct timeval tv;
    tv.tv_sec = (int)sec;
    tv.tv_usec = (int)((sec - (int)sec) * 1e6);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

static Hello my_hello() {
    Hello h;
    memset(&h, 0, sizeof h);
    h.magic = MAGIC;
    h.version = VERSION;
    h.pe = g.me;
    h.n = g.n;
    h.heap_size = g.heap_size;
    h.key = g.key;
    h.ok = 1;
    h.rep_mode = g.rep_mode;
    return h;
}

static bool hello_matches(const Hello &h) {
    return h.magic == MAGIC && h.version == (uint32_t)VERSION && h.n == (uint32_t)g.n &&
           h.heap_size == g.heap_size && h.key == g.key && h.rep_mode == (uint32_t)g.rep_mode;
}

static void add_peer(int pe, int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);     // no Nagle delay
    set_nonblocking(fd);
    peers[pe].fd = fd;
    peers[pe].open = true;
}

// one connection attempt that gives up after a second
static int try_connect(int pe) {
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;        // IPv4 or IPv6, whatever the hostfile says
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(g.host[pe].c_str(), std::to_string(g.port[pe]).c_str(), &hints, &res)) return -1;
    int fd = socket(res->ai_family, SOCK_STREAM, 0);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }
    int flags = fcntl(fd, F_GETFL);
    set_nonblocking(fd);
    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc < 0 && errno == EINPROGRESS) {
        struct pollfd p = {fd, POLLOUT, 0};
        int err = 1;
        socklen_t len = sizeof err;
        if (poll(&p, 1, 1000) == 1) getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
        rc = err ? -1 : 0;
    }
    if (rc < 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, flags);      // back to blocking for the handshake
    return fd;
}

static bool dial(int pe, double deadline) {
    while (pgas_wtime() < deadline) {
        int fd = try_connect(pe);
        if (fd < 0) {               // not started yet probably
            usleep(50000);
            continue;
        }
        set_recv_timeout(fd, deadline - pgas_wtime());
        Hello mine = my_hello(), h;
        if (send_all(fd, &mine, sizeof mine) && recv_all(fd, &h, sizeof h)) {
            if (hello_matches(h) && h.ok && h.pe == (uint32_t)pe) {
                add_peer(pe, fd);
                return true;
            }
            if (h.magic != MAGIC)
                fprintf(stderr, "pgas PE %d: port %d is used by some other program\n", g.me, g.port[pe]);
            else
                fprintf(stderr, "pgas PE %d: PE %d refused us (different key, heap size, hostfile, PGAS_REPLICATE or version)\n",
                        g.me, pe);
            close(fd);
            return false;
        }
        close(fd);
        usleep(50000);
    }
    fprintf(stderr, "pgas PE %d: can't reach PE %d at %s:%d\n", g.me, pe, g.host[pe].c_str(), g.port[pe]);
    return false;
}

// wait for all the PEs with a lower number to call us
static bool accept_all(int lfd, double deadline) {
    int got = 0;
    while (got < g.me) {
        double left = deadline - pgas_wtime();
        struct pollfd p = {lfd, POLLIN, 0};
        if (left <= 0 || poll(&p, 1, (int)(left * 1000) + 1) == 0) {
            fprintf(stderr, "pgas PE %d: only %d of %d lower PEs connected\n", g.me, got, g.me);
            return false;
        }
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) continue;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
        set_recv_timeout(fd, 2);
        Hello h, mine = my_hello();
        if (!recv_all(fd, &h, sizeof h)) {
            close(fd);
            continue;
        }
        mine.ok = hello_matches(h) && h.pe < (uint32_t)g.me && !peers[h.pe].open;
        send_all(fd, &mine, sizeof mine);
        if (!mine.ok) {
            fprintf(stderr, "pgas PE %d: rejected a connection, it's not from our job\n", g.me);
            close(fd);
            continue;
        }
        add_peer(h.pe, fd);
        got++;
    }
    return true;
}

// ---- running ----

// send as much as the socket will take. p.mu held
static void flush(Peer &p) {
    while (!p.out.empty()) {
        std::string &s = p.out.front();
        ssize_t k = send(p.fd, s.data() + p.out_pos, s.size() - p.out_pos, 0);
        if (k < 0) {
            if (errno == EINTR) continue;
            // a real error will show up in the read side too
            if (errno != EAGAIN && errno != EWOULDBLOCK) p.out.clear();
            return;
        }
        p.out_pos += k;
        if (p.out_pos == s.size()) {
            p.out.pop_front();
            p.out_pos = 0;
        }
    }
}

void transport_send(int pe, const Msg &m, const void *data) {
    Peer &p = peers[pe];
    if (!p.open) return;
    std::string s((const char *)&m, sizeof m);
    if (m.len) s.append((const char *)data, m.len);

    std::lock_guard<std::mutex> lk(p.mu);
    p.out.push_back(std::move(s));
    if (p.out.size() > 1) return;       // the progress thread is already on it
    flush(p);
    if (!p.out.empty()) (void)!write(wake_pipe[1], "x", 1);
}

// false if the connection is gone
static bool read_peer(int pe) {
    Peer &p = peers[pe];
    for (int i = 0; i < 100; i++) {     // limit so one busy peer can't starve the others
        char *dst;
        size_t want;
        if (p.hdr_got < sizeof(Msg)) {
            dst = (char *)&p.hdr + p.hdr_got;
            want = sizeof(Msg) - p.hdr_got;
        } else {
            dst = p.body.data() + p.body_got;
            want = p.body.size() - p.body_got;
        }
        ssize_t k = recv(p.fd, dst, want, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) return errno == EAGAIN || errno == EWOULDBLOCK;
        if (k == 0) return false;
        saw_peer(pe);

        if (p.hdr_got < sizeof(Msg)) {
            p.hdr_got += k;
            if (p.hdr_got < sizeof(Msg)) continue;
            if (p.hdr.magic != MAGIC || p.hdr.len > MAX_MSG) return false;
            p.body.resize(p.hdr.len);
            p.body_got = 0;
        } else {
            p.body_got += k;
        }
        if (p.body_got == p.body.size()) {
            handle_msg(pe, p.hdr, p.body.data());
            p.hdr_got = 0;
        }
    }
    return true;
}

static void progress_loop() {
    trace_who = "net";
    while (!stop) {
        std::vector<struct pollfd> fds;
        std::vector<int> who;
        fds.push_back({wake_pipe[0], POLLIN, 0});
        who.push_back(-1);
        for (int pe = 0; pe < g.n; pe++) {
            Peer &p = peers[pe];
            if (!p.open) continue;
            std::lock_guard<std::mutex> lk(p.mu);
            short events = POLLIN;
            if (!p.out.empty()) events |= POLLOUT;
            fds.push_back({p.fd, events, 0});
            who.push_back(pe);
        }
        if (poll(fds.data(), fds.size(), 100) <= 0) continue;

        if (fds[0].revents) {
            char junk[64];
            while (read(wake_pipe[0], junk, sizeof junk) > 0) {}
        }
        for (size_t i = 1; i < fds.size(); i++) {
            int pe = who[i];
            if (fds[i].revents & POLLOUT) {
                std::lock_guard<std::mutex> lk(peers[pe].mu);
                flush(peers[pe]);
            }
            if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (!read_peer(pe)) {
                    peers[pe].open = false;
                    peer_gone(pe);
                }
            }
        }
    }
}

bool transport_start() {
    if (pipe(wake_pipe) < 0) return false;
    set_nonblocking(wake_pipe[0]);
    set_nonblocking(wake_pipe[1]);

    // One IPv6 socket with V6ONLY off takes both IPv6 and IPv4 connections
    int lfd = socket(AF_INET6, SOCK_STREAM, 0);
    int one = 1, zero = 0;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(lfd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof addr);
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_any;
    addr.sin6_port = htons(g.port[g.me]);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) < 0 || listen(lfd, 128) < 0) {
        fprintf(stderr, "pgas PE %d: can't listen on port %d: %s\n", g.me, g.port[g.me], strerror(errno));
        close(lfd);
        return false;
    }
    set_nonblocking(lfd);

    // For each pair the lower PE dials and the higher one accepts. Dialing
    // first can't deadlock because the last PE has nobody to dial.
    double deadline = pgas_wtime() + g.start_timeout;
    bool ok = true;
    for (int pe = g.me + 1; pe < g.n && ok; pe++) ok = dial(pe, deadline);
    if (ok) ok = accept_all(lfd, deadline);
    close(lfd);
    if (ok) progress = new std::thread(progress_loop);
    return ok;
}

// Only shut it down here. The fd is closed in transport_stop, so another thread
// can't end up using a recycled fd number.
void transport_close(int pe) {
    peers[pe].open = false;
    shutdown(peers[pe].fd, SHUT_RDWR);
}

void transport_stop() {
    stop = true;
    (void)!write(wake_pipe[1], "x", 1);
    progress->join();
    for (int pe = 0; pe < g.n; pe++)
        if (peers[pe].fd >= 0) close(peers[pe].fd);
    close(wake_pipe[0]);
    close(wake_pipe[1]);
}
