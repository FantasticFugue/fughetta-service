#include <pybind11/pybind11.h>

#include <string>

namespace {
struct Counter {
    explicit Counter(int value) : value{value} {}
    int value;
};

auto add(int increment) -> int { return increment + 1; }
auto label(const std::string& name) -> std::string { return "item: " + name; }
} // namespace

PYBIND11_MODULE(fug_bindings_fixture, module) {
    namespace py = pybind11;
    py::class_<Counter>(module, "Counter").def(py::init<int>()).def_readonly("value", &Counter::value);
    module.def("adjust", &add, py::arg("increment"));
    module.def("adjust", &label, py::arg("name"));
}
