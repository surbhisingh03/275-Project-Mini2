// gRPC transport. Every PE runs a gRPC server and each pair of PEs shares one
// bidirectional stream (the lower PE dials the higher one). Messages on a
// stream arrive in the order they were sent, which F5's ordering relies on.
// Per peer: a reader thread that hands messages to handle_msg, and a writer
// thread, so a slow peer can never block the reader.
#include "internal.h"
#include "pgas.grpc.pb.h"

#include <deque>
#include <grpcpp/grpcpp.h>
#include <stdio.h>
#include <unistd.h>

using pgasrpc::Packet;
typedef grpc::ClientReaderWriter<Packet, Packet> ClientStream;
typedef grpc::ServerReaderWriter<Packet, Packet> ServerStream;

struct Peer {
    std::atomic<bool> open{false};
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Packet> out;
    bool closing = false;
    grpc::ClientContext *cctx = nullptr;
    grpc::ServerContext *sctx = nullptr;
    std::thread reader;                 // dialing side only
};

static Peer *peers = new Peer[MAX_PES];
static std::mutex start_mu;
static std::condition_variable start_cv;
static uint64_t accepted = 0;           // lower PEs that dialed us
static std::unique_ptr<grpc::Server> server;

static Packet to_packet(const Msg &m, const void *data) {
    Packet p;
    p.set_op(m.op);
    p.set_src(m.src);
    p.set_epoch(m.epoch);
    p.set_lpe(m.lpe);
    p.set_code(m.code);
    p.set_seq(m.seq);
    p.set_offset(m.offset);
    p.set_a(m.a);
    p.set_b(m.b);
    if (m.len) p.set_data(data, m.len);
    return p;
}

static Msg to_msg(const Packet &p) {
    Msg m;
    m.op = p.op();
    m.src = p.src();
    m.epoch = p.epoch();
    m.lpe = p.lpe();
    m.code = p.code();
    m.seq = p.seq();
    m.offset = p.offset();
    m.a = p.a();
    m.b = p.b();
    m.len = p.data().size();
    return m;
}

// what both sides must agree on
static uint64_t settings_hash() {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    for (int i = 0; i < g.n; i++) {
        for (char ch : g.c.host[i]) mix(ch);
        mix(g.c.port[i]);
    }
    return h;
}

static Packet hello(int code) {
    Msg m = new_msg(OP_HELLO);
    m.code = code;                          // VERSION, or <0 = refused
    m.a = g.n;
    m.b = g.heap_size;
    m.offset = (g.c.replication ? 1 : 0) | (g.c.sync ? 2 : 0);
    m.seq = settings_hash();
    return to_packet(m, NULL);
}

// "" if the other side's HELLO matches ours, else what differs
static std::string mismatch(const Packet &p) {
    char buf[200];
    if (p.code() != VERSION) snprintf(buf, sizeof buf, "library version %d vs ours %d (rebuild both)", p.code(), VERSION);
    else if (p.a() != g.n) snprintf(buf, sizeof buf, "their config lists %lld PEs, ours %d", (long long)p.a(), g.n);
    else if ((uint64_t)p.b() != g.heap_size)
        snprintf(buf, sizeof buf, "heap_size %lld MB vs ours %zu MB", (long long)p.b() >> 20, g.heap_size >> 20);
    else if ((p.offset() & 1) != (g.c.replication ? 1u : 0u)) snprintf(buf, sizeof buf, "replication on/off differs");
    else if (((p.offset() >> 1) & 1) != (g.c.sync ? 1u : 0u)) snprintf(buf, sizeof buf, "ack_mode sync/async differs");
    else if (p.seq() != settings_hash()) snprintf(buf, sizeof buf, "the host:port lines in the configs differ");
    else return "";
    return buf;
}

// Read until the stream ends; a second thread does the writes
template <class Stream>
static void run_stream(int pe, Stream *stream) {
    trace_who = "net";
    Peer &p = peers[pe];
    std::thread writer([&] {
        trace_who = "net";
        std::unique_lock<std::mutex> lk(p.mu);
        while (true) {
            p.cv.wait(lk, [&] { return p.closing || !p.out.empty(); });
            if (p.out.empty()) break;
            Packet pk = std::move(p.out.front());
            p.out.pop_front();
            lk.unlock();
            bool ok = stream->Write(pk);
            lk.lock();
            if (!ok) break;
        }
    });
    Packet pk;
    while (stream->Read(&pk)) handle_msg(pe, to_msg(pk), pk.data().data());
    p.open = false;
    peer_gone(pe);
    {
        std::lock_guard<std::mutex> lk(p.mu);
        p.closing = true;
        p.out.clear();
        p.cv.notify_all();
    }
    writer.join();
}

class Service : public pgasrpc::Pgas::Service {
    grpc::Status Connect(grpc::ServerContext *ctx, ServerStream *stream) override {
        Packet pk;
        if (!stream->Read(&pk)) return grpc::Status::OK;
        int pe = pk.src();
        std::string why = mismatch(pk);
        {
            std::lock_guard<std::mutex> lk(start_mu);
            if (why.empty() && (pe < 0 || pe >= g.me)) why = "only lower-numbered PEs dial us";
            if (why.empty() && peers[pe].open) {
                why = "PE " + std::to_string(pe) + " is already connected: two processes are using PE number " +
                      std::to_string(pe);
                fprintf(stderr, "pgas PE %d: refused a second process claiming to be PE %d (duplicate rank)\n",
                        g.me, pe);
            }
            if (!why.empty()) {
                stream->Write(hello(-1));
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, why);
            }
            peers[pe].sctx = ctx;
            peers[pe].open = true;
        }
        stream->Write(hello(VERSION));
        {
            std::lock_guard<std::mutex> lk(start_mu);
            accepted |= bit(pe);
            start_cv.notify_all();
        }
        run_stream(pe, stream);
        std::lock_guard<std::mutex> lk(peers[pe].mu);
        peers[pe].sctx = nullptr;
        return grpc::Status::OK;
    }
};
static Service *service = new Service;

// connect to a higher PE, retrying until the deadline (it may start later)
static int dial(int pe, int64_t deadline) {
    Peer &p = peers[pe];
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(-1);
    args.SetMaxSendMessageSize(-1);
    args.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 250);
    args.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 100);
    std::string addr = g.c.host[pe] + ":" + std::to_string(g.c.port[pe]);
    if (g.c.host[pe].find(':') != std::string::npos) addr = "[" + g.c.host[pe] + "]:" + std::to_string(g.c.port[pe]);
    auto channel = grpc::CreateCustomChannel(addr, grpc::InsecureChannelCredentials(), args);
    if (tracing()) trace("connecting to PE %d at %s (gRPC channel)", pe, addr.c_str());
    if (!channel->WaitForConnected(std::chrono::system_clock::now() + std::chrono::milliseconds(deadline - now_ms()))) {
        fprintf(stderr,
                "pgas PE %d: PE %d at %s did not answer within %d s. Is it started with the same config? "
                "Is the firewall blocking port %d?\n",
                g.me, pe, addr.c_str(), g.c.startup_ms / 1000, g.c.port[pe]);
        return PGAS_ERR_INIT;
    }
    p.cctx = new grpc::ClientContext;
    auto stub = pgasrpc::Pgas::NewStub(channel);
    std::shared_ptr<ClientStream> stream = stub->Connect(p.cctx);
    Packet pk;
    if (!stream->Write(hello(VERSION)) || !stream->Read(&pk) || pk.code() != VERSION) {
        grpc::Status st = stream->Finish();
        std::string why = st.error_message().empty() ? mismatch(pk) : st.error_message();
        fprintf(stderr, "pgas PE %d: PE %d refused us: %s\n", g.me, pe, why.c_str());
        return why.find("already connected") != std::string::npos ? PGAS_ERR_DUP_RANK : PGAS_ERR_INIT;
    }
    p.open = true;
    p.reader = std::thread([pe, stream] {
        run_stream(pe, stream.get());
        stream->WritesDone();
        stream->Finish();
    });
    return PGAS_OK;
}

bool transport_start(int *err) {
    grpc::ServerBuilder b;
    int port = 0;
    b.AddListeningPort("[::]:" + std::to_string(g.c.port[g.me]), grpc::InsecureServerCredentials(), &port);
    b.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
    b.SetMaxReceiveMessageSize(-1);
    b.SetMaxSendMessageSize(-1);
    b.RegisterService(service);
    server = b.BuildAndStart();
    if (!server || port == 0) {
        fprintf(stderr,
                "pgas PE %d: can't listen on port %d: it is in use. Is another process already running as PE %d? "
                "(an old run, or one stopped with Ctrl+Z: check with  lsof -i :%d)\n",
                g.me, g.c.port[g.me], g.me, g.c.port[g.me]);
        *err = PGAS_ERR_DUP_RANK;
        return false;
    }
    if (tracing()) trace("gRPC server listening on port %d", g.c.port[g.me]);
    int64_t deadline = now_ms() + g.c.startup_ms;
    for (int pe = g.me + 1; pe < g.n; pe++) {
        *err = dial(pe, deadline);
        if (*err) return false;
    }
    std::unique_lock<std::mutex> lk(start_mu);
    uint64_t lower = bit(g.me) - 1;
    auto wait = std::chrono::milliseconds(std::max<int64_t>(0, deadline - now_ms()));
    if (!start_cv.wait_for(lk, wait, [&] { return accepted == lower; })) {
        fprintf(stderr, "pgas PE %d: PEs %s never connected to us within %d s. Are they started, with the same config?\n",
                g.me, pe_set(lower & ~accepted).c_str(), g.c.startup_ms / 1000);
        *err = PGAS_ERR_INIT;
        return false;
    }
    return true;
}

void transport_send(int pe, const Msg &m, const void *data) {
    Peer &p = peers[pe];
    if (!p.open) return;
    Packet pk = to_packet(m, data);
    std::lock_guard<std::mutex> lk(p.mu);
    p.out.push_back(std::move(pk));
    p.cv.notify_one();
}

size_t transport_backlog(int pe) {
    std::lock_guard<std::mutex> lk(peers[pe].mu);
    return peers[pe].out.size();
}

void transport_stop() {
    for (int pe = 0; pe < g.n; pe++) {
        if (pe == g.me) continue;
        Peer &p = peers[pe];
        p.open = false;
        std::lock_guard<std::mutex> lk(p.mu);
        if (p.cctx) p.cctx->TryCancel();
        if (p.sctx) p.sctx->TryCancel();
    }
    for (int pe = 0; pe < g.n; pe++)
        if (peers[pe].reader.joinable()) peers[pe].reader.join();
    server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(1));
    server.reset();
}
