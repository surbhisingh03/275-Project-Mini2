// P2: what does a hop cost, and what does our library cost?
//
//   relay tcp-echo PORT                  B: answers every message with a short ack (raw socket)
//   relay tcp-client HOST PORT NAME      A: round trips to a tcp-echo
//   relay grpc-echo PORT                 B: same, over a gRPC stream
//   relay grpc-server PORT HOST PORT2    S: a cache-style server: stores each message,
//                                           forwards it to the grpc-echo at HOST:PORT2,
//                                           and acks A only after B acked
//   relay grpc-client HOST PORT NAME     A: round trips to a grpc-echo or a grpc-server
//
// The client sends 8 B - 1 MB messages and prints "P2,NAME,size,p50_us|p99_us,v".
// The gRPC modes use the library's own Packet message and the same kind of
// bidirectional stream (Pgas.Connect), so the rows compare like with like:
//   tcp_direct       A -> B, raw socket                  the floor: network + OS
//   grpc_direct      A -> B, plain gRPC                  + gRPC and protobuf
//   pgas_put         A -> B, our library (bench latency) + our library (checks, ids, threads)
//   grpc_via_server  A -> S -> B, plain gRPC             the cache-server pattern: 2 hops
#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <errno.h>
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

#include <grpcpp/grpcpp.h>

#include "pgas.grpc.pb.h"

using pgasrpc::Packet;

static const int SIZES[] = {8, 64, 512, 4096, 32768, 262144, 1048576};

static double now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// time `round_trip` for every size and print the CSV lines
template <class F>
static void measure(const char *name, F round_trip) {
    for (int size : SIZES) {
        int iters = size > 100000 ? 200 : 2000;
        std::string data(size, 'x');
        std::vector<double> t;
        for (int i = 0; i < iters + 20; i++) {
            double start = now();
            if (!round_trip(data)) {
                fprintf(stderr, "relay: connection lost\n");
                exit(1);
            }
            if (i >= 20) t.push_back(now() - start);    // skip warm-up
        }
        std::sort(t.begin(), t.end());
        printf("P2,%s,%d,p50_us,%.3f\n", name, size, t[t.size() / 2] * 1e6);
        printf("P2,%s,%d,p99_us,%.3f\n", name, size, t[t.size() * 99 / 100] * 1e6);
        fflush(stdout);
    }
}

// ---------------------------------------------------------------- raw TCP

static bool send_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        ssize_t k = send(fd, p, n, 0);
        if (k <= 0) return false;
        p += k;
        n -= k;
    }
    return true;
}

static bool recv_all(int fd, char *p, size_t n) {
    while (n > 0) {
        ssize_t k = recv(fd, p, n, 0);
        if (k <= 0) return false;
        p += k;
        n -= k;
    }
    return true;
}

// a message is a 4 byte length and then the data
static bool send_msg(int fd, const std::string &v) {
    uint32_t n = v.size();
    return send_all(fd, (const char *)&n, 4) && send_all(fd, v.data(), n);
}

static bool recv_msg(int fd, std::string &v) {
    uint32_t n;
    if (!recv_all(fd, (char *)&n, 4) || n > (64u << 20)) return false;
    v.resize(n);
    return n == 0 || recv_all(fd, &v[0], n);
}

static void no_delay(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

static int accept_one(int port) {
    int lfd = socket(AF_INET6, SOCK_STREAM, 0), one = 1, zero = 0;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(lfd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);    // IPv4 too
    struct sockaddr_in6 a;
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_any;
    a.sin6_port = htons(port);
    if (bind(lfd, (struct sockaddr *)&a, sizeof a) < 0 || listen(lfd, 1) < 0) {
        fprintf(stderr, "relay: can't listen on port %d: %s\n", port, strerror(errno));
        exit(1);
    }
    int fd = accept(lfd, NULL, NULL);
    no_delay(fd);
    return fd;
}

static int connect_to(const char *host, const char *port) {
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res)) {
        fprintf(stderr, "relay: can't resolve %s\n", host);
        exit(1);
    }
    for (int i = 0; i < 200; i++) {    // up to 10 s for the other side to start
        int fd = socket(res->ai_family, SOCK_STREAM, 0);
        if (connect(fd, res->ai_addr, res->ai_addrlen) == 0) {
            no_delay(fd);
            return fd;
        }
        close(fd);
        usleep(50000);
    }
    fprintf(stderr, "relay: nothing answers at %s:%s (started the other side? firewall?)\n", host, port);
    exit(1);
}

// ---------------------------------------------------------------- gRPC

static std::string target(const char *host, const char *port) {
    std::string h = host;
    if (h.find(':') != std::string::npos && h[0] != '[') h = "[" + h + "]";    // IPv6
    return h + ":" + port;
}

static std::shared_ptr<grpc::Channel> dial(const std::string &where) {
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(64 << 20);
    args.SetMaxSendMessageSize(64 << 20);
    auto ch = grpc::CreateCustomChannel(where, grpc::InsecureChannelCredentials(), args);
    if (!ch->WaitForConnected(std::chrono::system_clock::now() + std::chrono::seconds(10))) {
        fprintf(stderr, "relay: nothing answers at %s (started the other side? firewall?)\n", where.c_str());
        exit(1);
    }
    return ch;
}

// B: ack every packet with its seq, like the library's PUT_ACK
class Echo final : public pgasrpc::Pgas::Service {
    grpc::Status Connect(grpc::ServerContext *, grpc::ServerReaderWriter<Packet, Packet> *s) override {
        Packet in, ack;
        while (s->Read(&in)) {
            ack.set_seq(in.seq());
            if (!s->Write(ack)) break;
        }
        return grpc::Status::OK;
    }
};

// S: keep a copy (it's a cache), pass it on to B, ack A once B acked
class Server final : public pgasrpc::Pgas::Service {
  public:
    explicit Server(std::string b) : b_(std::move(b)) {}

  private:
    std::string b_;
    grpc::Status Connect(grpc::ServerContext *, grpc::ServerReaderWriter<Packet, Packet> *a) override {
        auto stub = pgasrpc::Pgas::NewStub(dial(b_));
        grpc::ClientContext ctx;
        auto b = stub->Connect(&ctx);
        std::string store;
        Packet in, ack;
        while (a->Read(&in)) {
            store = in.data();
            if (!b->Write(in) || !b->Read(&ack) || !a->Write(ack)) break;
        }
        b->WritesDone();
        return grpc::Status::OK;
    }
};

static void serve(grpc::Service *svc, const char *port) {
    grpc::ServerBuilder sb;
    int bound = 0;
    sb.AddListeningPort(std::string("[::]:") + port, grpc::InsecureServerCredentials(), &bound);
    sb.SetMaxReceiveMessageSize(64 << 20);
    sb.SetMaxSendMessageSize(64 << 20);
    sb.RegisterService(svc);
    auto server = sb.BuildAndStart();
    if (!server || !bound) {
        fprintf(stderr, "relay: can't listen on port %s (in use?)\n", port);
        exit(1);
    }
    server->Wait();
}

static void grpc_client(const char *host, const char *port, const char *name) {
    auto stub = pgasrpc::Pgas::NewStub(dial(target(host, port)));
    grpc::ClientContext ctx;
    auto s = stub->Connect(&ctx);
    Packet p, ack;
    uint64_t seq = 0;
    measure(name, [&](const std::string &data) {
        p.set_seq(++seq);
        p.set_data(data);
        return s->Write(p) && s->Read(&ack) && ack.seq() == seq;
    });
    s->WritesDone();
    ctx.TryCancel();
}

int main(int argc, char **argv) {
    std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "tcp-echo" && argc == 3) {
        int fd = accept_one(atoi(argv[2]));
        std::string msg, ack;
        while (recv_msg(fd, msg) && send_msg(fd, ack)) {}
    } else if (mode == "tcp-client" && argc == 5) {
        int fd = connect_to(argv[2], argv[3]);
        std::string ack;
        measure(argv[4], [&](const std::string &data) { return send_msg(fd, data) && recv_msg(fd, ack); });
    } else if (mode == "grpc-echo" && argc == 3) {
        Echo e;
        serve(&e, argv[2]);
    } else if (mode == "grpc-server" && argc == 5) {
        Server s(target(argv[3], argv[4]));
        serve(&s, argv[2]);
    } else if (mode == "grpc-client" && argc == 5) {
        grpc_client(argv[2], argv[3], argv[4]);
    } else {
        fprintf(stderr,
                "usage: relay tcp-echo PORT | relay tcp-client HOST PORT NAME\n"
                "       relay grpc-echo PORT | relay grpc-server PORT HOST PORT2 | relay grpc-client HOST PORT NAME\n");
        return 2;
    }
    return 0;
}
