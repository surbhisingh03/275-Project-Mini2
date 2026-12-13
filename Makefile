CXX ?= c++
CC ?= cc
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra -Wpedantic -Iinclude -fPIC -pthread
CFLAGS ?= -std=c11 -O2 -g -Wall -Wextra -Wpedantic -Iinclude
LDFLAGS ?= -pthread

.PHONY: all test demo clean

<<<<<<< Updated upstream
all: build/libpgas.a build/libpgas.so build/test_core build/test_c_api build/bench build/pi build/prodcons

$(shell mkdir -p build)
=======
OBJS = $(B)/init.o $(B)/heap.o $(B)/message.o $(B)/rma.o $(B)/coll.o $(B)/member.o $(B)/replica.o \
       $(B)/transport_$(TRANSPORT).o

PROGS = $(B)/test_core $(B)/test_sync $(B)/test_c_api $(B)/bench $(B)/pi $(B)/prodcons \
        $(B)/counter $(B)/kvtable $(B)/heat $(B)/failover $(B)/mixed $(B)/buddy
>>>>>>> Stashed changes

build/pgas.o: src/pgas.cpp include/pgas.h
	$(CXX) $(CXXFLAGS) -c src/pgas.cpp -o build/pgas.o

build/libpgas.a: build/pgas.o
	ar rcs $@ build/pgas.o

build/libpgas.so: build/pgas.o
	$(CXX) -shared -o $@ build/pgas.o $(LDFLAGS)

build/test_core: tests/test_core.cpp build/libpgas.a include/pgas.h
	$(CXX) $(CXXFLAGS) -o $@ tests/test_core.cpp build/libpgas.a $(LDFLAGS)

build/bench: tests/bench.cpp build/libpgas.a include/pgas.h
	$(CXX) $(CXXFLAGS) -o $@ tests/bench.cpp build/libpgas.a $(LDFLAGS)

build/pi: examples/pi.cpp build/libpgas.a include/pgas.h
	$(CXX) $(CXXFLAGS) -o $@ examples/pi.cpp build/libpgas.a $(LDFLAGS)

build/prodcons: examples/prodcons.cpp build/libpgas.a include/pgas.h
	$(CXX) $(CXXFLAGS) -o $@ examples/prodcons.cpp build/libpgas.a $(LDFLAGS)

build/test_c_api.o: tests/test_c_api.c include/pgas.h
	$(CC) $(CFLAGS) -c tests/test_c_api.c -o build/test_c_api.o

build/test_c_api: build/test_c_api.o build/libpgas.a
	$(CXX) -o $@ build/test_c_api.o build/libpgas.a $(LDFLAGS)

test: all
<<<<<<< Updated upstream
	./scripts/pgasrun -n 1 ./build/test_c_api
	./scripts/pgasrun -n 2 ./build/test_c_api
	./scripts/pgasrun -n 1 ./build/test_core
	./scripts/pgasrun -n 3 ./build/test_core
	./scripts/pgasrun -n 4 ./build/test_core
	./scripts/pgasrun -n 2 ./build/bench
=======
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
>>>>>>> Stashed changes

demo: all
	./scripts/pgasrun -n 4 ./build/prodcons
	./scripts/pgasrun -n 4 ./build/pi

clean:
	rm -rf build
<<<<<<< Updated upstream
=======

.PHONY: all test test-replica test-python demo bench grpc test-grpc clean
.SECONDARY:
>>>>>>> Stashed changes
