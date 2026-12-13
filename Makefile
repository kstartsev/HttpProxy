CXX      ?= c++
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -pthread -Icommon -Isrc
LDFLAGS  += -pthread

BUILD := build
ifdef SAN
  BUILD := build-$(SAN)
  CXXFLAGS += -fsanitize=$(SAN) -fno-omit-frame-pointer
  LDFLAGS  += -fsanitize=$(SAN)
endif

SRCS   := $(wildcard common/*.cpp src/*.cpp)
OBJS   := $(SRCS:%.cpp=$(BUILD)/%.o)
TARGET := $(BUILD)/httpproxy

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $^

$(BUILD)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

clean:
	rm -rf build build-*

-include $(OBJS:.o=.d)

.PHONY: all clean
