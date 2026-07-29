CXX ?= c++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -pthread

monitor: monitor.cpp
	$(CXX) $(CXXFLAGS) -o $@ monitor.cpp

# Run the built-in self-check against the sample files in fixtures/.
test: monitor
	./monitor --selftest

clean:
	rm -f monitor

.PHONY: test clean
