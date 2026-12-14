# libpgas over gRPC. Needs: brew install grpc pkg-config
CXX = c++
CC = cc
PKGS = grpc++ protobuf
CXXFLAGS = -std=c++17 -O2 -g -Wall -Wextra -Iinclude -Ibuild/gen -fPIC -pthread `pkg-config --cflags $(PKGS)`
CFLAGS = -std=c11 -O2 -g -Wall -Wextra -Iinclude
LIBS = -pthread `pkg-config --libs $(PKGS)`
B = build

SRC = config init trace message transport_grpc heap rma lock coll member memory
OBJS = $(SRC:%=$(B)/%.o) $(B)/gen/pgas.pb.o $(B)/gen/pgas.grpc.pb.o

TESTS = basics counter stayalive bakery
BENCH = bench relay
PROGS = $(TESTS:%=$(B)/%) $(BENCH:%=$(B)/%)

all: $(B)/libpgas.a $(B)/libpgas.so $(PROGS)

$(B)/gen/pgas.pb.cc: proto/pgas.proto
	@mkdir -p $(B)/gen
	protoc -Iproto --cpp_out=$(B)/gen --grpc_out=$(B)/gen \
		--plugin=protoc-gen-grpc=`which grpc_cpp_plugin` proto/pgas.proto
$(B)/gen/pgas.grpc.pb.cc: $(B)/gen/pgas.pb.cc

$(B)/gen/%.o: $(B)/gen/%.cc
	$(CXX) $(CXXFLAGS) -w -c $< -o $@

$(B)/%.o: src/%.cpp src/internal.h include/pgas.h $(B)/gen/pgas.pb.cc
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/libpgas.a: $(OBJS)
	rm -f $@
	ar rcs $@ $^

$(B)/libpgas.so: $(OBJS)
	$(CXX) -shared -o $@ $^ $(LIBS)

# test and benchmark programs only use the C header
$(B)/%: tests/%.cpp $(B)/libpgas.a tests/common.h include/pgas.h
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Iinclude -o $@ $< $(B)/libpgas.a $(LIBS)

$(B)/bench: bench/bench.cpp $(B)/libpgas.a tests/common.h include/pgas.h
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Iinclude -Itests -o $@ $< $(B)/libpgas.a $(LIBS)

# P2 baselines: raw TCP and plain gRPC (the library's Packet, no libpgas)
$(B)/relay: bench/relay.cpp $(B)/gen/pgas.pb.o $(B)/gen/pgas.grpc.pb.o
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LIBS)

# demo cases F1, C1, C2, C6, C8, C9, C10 + startup errors (local processes)
test: all
	./scripts/run_tests.sh

# performance experiments P1, P2, P7, P8, P9 on this machine, CSVs in results/local/
bench: all
	./scripts/run_bench.sh

clean:
	rm -rf $(B)

.PHONY: all test bench clean
.SECONDARY:
