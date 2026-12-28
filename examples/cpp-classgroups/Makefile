# make          build and run the example
# make test     all tests, for each compiler in CXXS
# make dot      the architecture graph of the example (Graphviz)
# make bench    run-time benchmark
# make clean
CXX      ?= g++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Wpedantic
CXXS     ?= $(CXX)
BUILD    := build
HEADERS  := include/classgroup.hpp $(wildcard example/*.hpp)

.PHONY: run test dot bench clean
run: $(BUILD)/example
	$(BUILD)/example

$(BUILD)/example: example/main.cpp example/runtime.cpp $(HEADERS)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -Iinclude -Iexample example/main.cpp example/runtime.cpp -o $@

$(BUILD)/bench: bench/runtime.cpp include/classgroup.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -Iinclude $< -o $@

test:
	./run_tests.sh $(CXXS)

dot: $(BUILD)/example
	@$(BUILD)/example --dot

bench: $(BUILD)/bench
	$(BUILD)/bench

clean:
	rm -rf $(BUILD)
