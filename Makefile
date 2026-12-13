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

TESTS = counter inventory msgpass bakery stayalive errors basics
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

$(B)/relay: bench/relay.cpp
	$(CXX) -std=c++17 -O2 -g -Wall -o $@ $<

# correctness cases C1-C12 on this machine (local processes)
test: all
	./scripts/run_tests.sh

# performance experiments P1-P10 on this machine, CSVs in results/
bench: all
	./scripts/run_bench.sh

clean:
	rm -rf $(B)

.PHONY: all test bench clean
.SECONDARY:
