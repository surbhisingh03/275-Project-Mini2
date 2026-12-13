// gRPC version of the transport, to compare with TCP. Build with "make grpc".
// Each pair of PEs has one bidirectional stream. A thread per peer does the
// reading and another one does the writing.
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
    bool closing = false;           // writer should finish the queue and stop
    grpc::ClientContext *cctx = nullptr;    // one of these two is set
    grpc::ServerContext *sctx = nullptr;
    std::thread reader;             // only on the dialing side
};

static Peer *peers = new Peer[MAX_PES];
static std::mutex start_mu;
static std::condition_variable start_cv;
static int accepted = 0;
static std::unique_ptr<grpc::Server> server;

static Packet to_packet(const Msg &m, const void *data) {
    Packet p;
    p.set_op(m.op);
    p.set_src(m.src);
    p.set_epoch(m.epoch);
    p.set_target(m.target);
    p.set_code(m.code);
    p.set_seq(m.seq);
    p.set_offset(m.offset);
    p.set_a(m.a);
    p.set_b(m.b);
    if (m.len) p.set_data(data, m.len);
    return p;
}

static Msg to_msg(const Packet &p) {
    Msg m = new_msg(p.op());
    m.src = p.src();
    m.epoch = p.epoch();
    m.target = p.target();
    m.code = p.code();
    m.seq = p.seq();
    m.offset = p.offset();
    m.a = p.a();
    m.b = p.b();
    m.len = p.data().size();
    return m;
}

// HELLO uses the spare fields for the things both sides must agree on
static Packet hello() {
    Msg m = new_msg(OP_HELLO);
    m.code = VERSION;
    m.epoch = g.n;
    m.seq = g.key;
    m.offset = g.heap_size;
    m.a = g.rep_mode;
    return to_packet(m, NULL);
}

static bool hello_matches(const Packet &p) {
    return p.op() == OP_HELLO && p.code() == VERSION && p.epoch() == (uint32_t)g.n &&
           p.seq() == g.key && p.offset() == g.heap_size && p.a() == g.rep_mode;
}

// Read until the stream ends, with a second thread doing the writes. The reader
// must never block on a write or two PEs could get stuck on each other.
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
        {
            std::lock_guard<std::mutex> lk(start_mu);
            if (!hello_matches(pk) || pe >= g.me || peers[pe].open) {
                fprintf(stderr, "pgas PE %d: rejected a connection, it's not from our job\n", g.me);
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, "not our job");
            }
            peers[pe].sctx = ctx;
            peers[pe].open = true;
        }
        stream->Write(hello());
        {
            std::lock_guard<std::mutex> lk(start_mu);
            accepted++;
            start_cv.notify_all();
        }
        run_stream(pe, stream);
        {
            std::lock_guard<std::mutex> lk(peers[pe].mu);
            peers[pe].sctx = nullptr;
        }
        return grpc::Status::OK;
    }
};
static Service *service = new Service;

static bool dial(int pe, double deadline) {
    Peer &p = peers[pe];
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(-1);
    args.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 200);
    std::string addr = g.host[pe] + ":" + std::to_string(g.port[pe]);
    auto channel = grpc::CreateCustomChannel(addr, grpc::InsecureChannelCredentials(), args);
    auto wait = std::chrono::milliseconds((int)((deadline - pgas_wtime()) * 1000));
    if (!channel->WaitForConnected(std::chrono::system_clock::now() + wait)) {
        fprintf(stderr, "pgas PE %d: can't reach PE %d at %s\n", g.me, pe, addr.c_str());
        return false;
    }
    p.cctx = new grpc::ClientContext;
    auto stub = pgasrpc::Pgas::NewStub(channel);
    std::shared_ptr<ClientStream> stream = stub->Connect(p.cctx);
    Packet pk;
    if (!stream->Write(hello()) || !stream->Read(&pk) || !hello_matches(pk)) {
        fprintf(stderr, "pgas PE %d: PE %d refused us\n", g.me, pe);
        return false;
    }
    p.open = true;
    p.reader = std::thread([pe, stream] {
        run_stream(pe, stream.get());
        stream->WritesDone();
        stream->Finish();
    });
    return true;
}

bool transport_start() {
    grpc::ServerBuilder b;
    int port = 0;
    b.AddListeningPort("0.0.0.0:" + std::to_string(g.port[g.me]), grpc::InsecureServerCredentials(), &port);
    b.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
    b.SetMaxReceiveMessageSize(-1);
    b.RegisterService(service);
    server = b.BuildAndStart();
    if (!server || port == 0) {
        fprintf(stderr, "pgas PE %d: can't listen on port %d\n", g.me, g.port[g.me]);
        return false;
    }
    double deadline = pgas_wtime() + g.start_timeout;
    for (int pe = g.me + 1; pe < g.n; pe++)
        if (!dial(pe, deadline)) return false;
    std::unique_lock<std::mutex> lk(start_mu);
    auto wait = std::chrono::duration<double>(deadline - pgas_wtime());
    if (!start_cv.wait_for(lk, wait, [] { return accepted == g.me; })) {
        fprintf(stderr, "pgas PE %d: only %d of %d lower PEs connected\n", g.me, accepted, g.me);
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

void transport_close(int pe) {
    Peer &p = peers[pe];
    p.open = false;
    std::lock_guard<std::mutex> lk(p.mu);
    if (p.cctx) p.cctx->TryCancel();
    if (p.sctx) p.sctx->TryCancel();
}

void transport_stop() {
    for (int pe = 0; pe < g.n; pe++)
        if (pe != g.me) transport_close(pe);
    for (int pe = 0; pe < g.n; pe++)
        if (peers[pe].reader.joinable()) peers[pe].reader.join();
    server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(1));
    server.reset();
}
