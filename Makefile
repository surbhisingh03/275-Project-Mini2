CXX ?= c++
CC ?= cc
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra -Wpedantic -Iinclude -fPIC -pthread
CFLAGS ?= -std=c11 -O2 -g -Wall -Wextra -Wpedantic -Iinclude
LDFLAGS ?= -pthread

.PHONY: all test demo clean

all: build/libpgas.a build/libpgas.so build/test_core build/test_c_api build/bench build/pi build/prodcons

$(shell mkdir -p build)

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
	./scripts/pgasrun -n 1 ./build/test_c_api
	./scripts/pgasrun -n 2 ./build/test_c_api
	./scripts/pgasrun -n 1 ./build/test_core
	./scripts/pgasrun -n 3 ./build/test_core
	./scripts/pgasrun -n 4 ./build/test_core
	./scripts/pgasrun -n 2 ./build/bench

demo: all
	./scripts/pgasrun -n 4 ./build/prodcons
	./scripts/pgasrun -n 4 ./build/pi

clean:
	rm -rf build
