CXXFLAGS = -std=c++23 -Wall -Wextra -Werror
REPORTS ?= build
objects = build/main.o build/render.o build/summary.o

report: $(objects)
	$(CXX) $(objects) -o $@

build/%.o: %.cpp $(wildcard *.hpp)
	@mkdir -p build $(REPORTS)
	$(CXX) $(CXXFLAGS) -fdiagnostics-add-output=sarif:file=$(REPORTS)/$*.sarif -c $< -o $@
