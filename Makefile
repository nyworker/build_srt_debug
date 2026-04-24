CXX      ?= g++
CXXFLAGS  = -std=c++14 -Wall -Wextra -O2 $(shell pkg-config --cflags srt)
LDFLAGS   = $(shell pkg-config --libs srt)
TARGET    = srt_debug_recv
SRC       = srt_debug_recv.cpp

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGET)
