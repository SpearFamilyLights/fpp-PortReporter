# Unit tests for the parts that do not need FPP. Any Linux with g++ will do:
#
#   make -C test                          build and run
#   make -C test SAN=-fsanitize=thread    the same under the thread sanitizer
#   make -C test SAN=-fsanitize=address,undefined

CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra -pthread
BUILD ?= build
SAN ?=

SRC = ../src/PortMap.cpp ../src/FrameSums.cpp ../src/Payload.cpp ../src/SeqFile.cpp ../src/SeqFolder.cpp ../src/CurrentReader.cpp test_core.cpp
HDR = $(wildcard ../src/*.h)

run: $(BUILD)/test_core
	$(BUILD)/test_core

# The compiler and its flags are part of what the program is built from: this
# file changes when they do, so a run with another SAN builds again and does
# not quietly run the last program.
$(BUILD)/flags: FORCE
	@mkdir -p $(BUILD)
	@echo '$(CXX) $(CXXFLAGS) $(SAN)' | cmp -s - $@ || echo '$(CXX) $(CXXFLAGS) $(SAN)' > $@

$(BUILD)/test_core: $(SRC) $(HDR) Makefile $(BUILD)/flags
	$(CXX) $(CXXFLAGS) $(SAN) -I../src $(SRC) -o $@

clean:
	rm -rf $(BUILD)

FORCE:
.PHONY: run clean FORCE
