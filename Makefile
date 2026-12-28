CXX      ?= c++
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra -Wpedantic
CPPFLAGS += -Iinclude -Isrc
BUILD    ?= build

LIB_SRCS := src/db.cc src/crc32.cc
LIB_OBJS := $(LIB_SRCS:%.cc=$(BUILD)/%.o)
HEADERS  := include/logkv/db.h src/crc32.h

.PHONY: all test crash-demo power-cut bench growth sanitize clean

all: $(BUILD)/logkv $(BUILD)/test_db $(BUILD)/logkv_bench $(BUILD)/logkv_growth

$(BUILD)/%.o: %.cc $(HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD)/liblogkv.a: $(LIB_OBJS)
	ar rcs $@ $^

$(BUILD)/logkv: $(BUILD)/tools/logkv_cli.o $(BUILD)/liblogkv.a
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BUILD)/test_db: $(BUILD)/tests/test_db.o $(BUILD)/liblogkv.a
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BUILD)/logkv_bench: $(BUILD)/bench/bench.o $(BUILD)/liblogkv.a
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BUILD)/logkv_growth: $(BUILD)/bench/growth.o $(BUILD)/liblogkv.a
	$(CXX) $(CXXFLAGS) $^ -o $@ -pthread

test: $(BUILD)/test_db
	$(BUILD)/test_db

crash-demo: $(BUILD)/logkv
	python3 scripts/crash_demo.py --bin $(BUILD)/logkv

$(BUILD)/powercut_trace.so: tools/powercut/trace.cc
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -shared -fPIC $< -o $@ -ldl

power-cut: $(BUILD)/logkv $(BUILD)/powercut_trace.so
	python3 scripts/power_cut.py --bin $(BUILD)/logkv --tracer $(BUILD)/powercut_trace.so --csv $(BUILD)/power_cut.csv

# Writes results/bench.csv (raw per-run numbers), results/bench.txt (summary)
# and results/bench-env.txt (machine, compiler, commit).
bench: $(BUILD)/logkv_bench
	@mkdir -p results
	@{ date -u; uname -srm; sysctl -n machdep.cpu.brand_string 2>/dev/null || grep -m1 "model name" /proc/cpuinfo; $(CXX) --version | head -1; \
	   echo "CXXFLAGS=$(CXXFLAGS)"; git rev-parse HEAD 2>/dev/null; } > results/bench-env.txt
	$(BUILD)/logkv_bench --csv results/bench.csv | tee results/bench.txt

# Same live data, growing log: 3 runs per size, one process each.
growth: $(BUILD)/logkv_growth
	python3 scripts/growth.py --bin $(BUILD)/logkv_growth --csv results/growth.csv | tee results/growth.txt

# AddressSanitizer + UndefinedBehaviorSanitizer build of the test suite.
sanitize:
	$(MAKE) BUILD=build-asan \
	  CXXFLAGS="-std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" \
	  test

clean:
	rm -rf build build-asan
