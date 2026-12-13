CXX = c++
CC = cc
CXXFLAGS = -std=c++17 -O2 -g -Wall -Wextra -Iinclude -fPIC -pthread
CFLAGS = -std=c11 -O2 -g -Wall -Wextra -Iinclude

# B is the output folder, TRANSPORT is tcp or grpc. "make grpc" changes both.
B = build
TRANSPORT = tcp
LIBS = -pthread

OBJS = $(B)/init.o $(B)/heap.o $(B)/message.o $(B)/rma.o $(B)/coll.o $(B)/member.o $(B)/replica.o \
       $(B)/transport_$(TRANSPORT).o

PROGS = $(B)/test_core $(B)/test_sync $(B)/test_c_api $(B)/bench $(B)/pi $(B)/prodcons \
        $(B)/counter $(B)/kvtable $(B)/heat $(B)/failover $(B)/mixed $(B)/buddy

all: $(B)/libpgas.a $(B)/libpgas.so $(PROGS) $(B)/baseline

$(B)/%.o: src/%.cpp src/internal.h include/pgas.h
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/%.o: tests/%.cpp include/pgas.h
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/%.o: examples/%.cpp include/pgas.h
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/%.o: tests/%.c include/pgas.h
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/%.o: examples/%.c include/pgas.h
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/libpgas.a: $(OBJS) $(PB)
	rm -f $@
	ar rcs $@ $^

$(B)/libpgas.so: $(OBJS) $(PB)
	$(CXX) -shared -o $@ $^ $(LIBS)

$(PROGS): $(B)/%: $(B)/%.o $(B)/libpgas.a
	$(CXX) -o $@ $< $(B)/libpgas.a $(LIBS)

$(B)/baseline: $(B)/baseline.o
	$(CXX) -o $@ $<

test: all
	./scripts/pgasrun -n 2 ./$(B)/test_c_api
	for n in 1 2 3 4; do \
		./scripts/pgasrun -n $$n ./$(B)/test_core || exit 1; \
		./scripts/pgasrun -n $$n ./$(B)/test_sync || exit 1; \
	done
	./scripts/pgasrun -n 3 ./$(B)/counter 2000
	./scripts/pgasrun -n 3 ./$(B)/kvtable
	./scripts/pgasrun -n 3 ./$(B)/heat 30000 100
	./scripts/test_fault.sh $(B)

# buddy replication and failover, features 15 and 16
test-replica: all
	./scripts/test_buddy.sh $(B)

# C and Python PEs in the same job
test-python: all
	./scripts/pgasrun -n 4 ./scripts/mixed.sh

demo: all
	./scripts/pgasrun -n 4 ./$(B)/prodcons
	./scripts/pgasrun -n 4 ./$(B)/counter
	./scripts/pgasrun -n 4 ./$(B)/pi

bench: all
	./scripts/bench.sh

# gRPC version, needs grpc and protobuf (brew install grpc)
GRPC_PKGS = grpc++ protobuf
grpc: build/grpc/pgas.pb.cc
	$(MAKE) all $(GRPC_ARGS)

test-grpc: grpc
	$(MAKE) test $(GRPC_ARGS)

GRPC_ARGS = B=build/grpc TRANSPORT=grpc \
	PB="build/grpc/pgas.pb.o build/grpc/pgas.grpc.pb.o" \
	CXXFLAGS="-std=c++17 -O2 -g -Iinclude -Ibuild/grpc -fPIC -pthread `pkg-config --cflags $(GRPC_PKGS)`" \
	LIBS="-pthread `pkg-config --libs $(GRPC_PKGS)`"

build/grpc/pgas.pb.cc: proto/pgas.proto
	@mkdir -p build/grpc
	protoc -Iproto --cpp_out=build/grpc --grpc_out=build/grpc \
		--plugin=protoc-gen-grpc=`which grpc_cpp_plugin` proto/pgas.proto

build/grpc/%.pb.o: build/grpc/%.pb.cc
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf build

.PHONY: all test test-replica test-python demo bench grpc test-grpc clean
.SECONDARY:
