from fug_bindings_fixture import Counter, adjust

value: int = adjust(Counter(3).value)
name: str = adjust("widget")
assert value == 4 and name == "item: widget"
