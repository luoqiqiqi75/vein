"""Local changes, merging and repeated names. No service required."""
from ve import COPY_STRICT, Data

target = Data("target")
target.at("keep").set(7)
target.at("limit").set(100)
node = target.at("tick")
node.set(0)
stop = node.on_changed(lambda e: print("changed", e.old_value, "->", e.value))
node.set(0)     # Notify even when unchanged.
node.update(0)  # Suppress an unchanged write.

source = Data("source")
source.at("tick").set(42)
source.at("limit").set(None)  # Replace the value and keep the node.
source.at("items").set([])
source.append("tag").set("first")
source.append("tag").set("second")
target.copy(source)
print("merge", target.get("keep"), target.get("tick"), target.get("tag#1"))
print("empty values", target.find("limit").get(), target.get("items"))
stop()
target.copy(source, COPY_STRICT)
print("strict", target.find("keep"), target.get("tag#0"), target.get("tag#1"))
