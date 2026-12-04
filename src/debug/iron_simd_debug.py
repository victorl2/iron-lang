"""Iron vector and mask display shared by the debugger adapters."""
import re


def simd_type(name):
    match = re.fullmatch(r"(?:struct )?Iron_(Simd|Mask)_(u?int(8|16|32|64)_t|float|double)x(\d+)", name or "")
    if not match:
        return None
    kind, lane, bits, count = match.groups()
    if kind == "Mask":
        prefix = "M"
    else:
        prefix = "F" if lane in ("float", "double") else "U" if lane.startswith("u") else "I"
    width = int(bits) if bits else 32 if lane == "float" else 64
    return prefix, width, int(count)


def simd_summary(shape, lanes):
    prefix, width, count = shape
    alias = f"{prefix}{width}x{count}"
    if prefix == "M":
        active = [i for i, lane in enumerate(lanes) if lane]
        packed = sum(1 << i for i in active)
        return f"{alias} 0b{packed:0{count}b} {active}"
    def display(lane):
        if prefix == "U" and width == 8 and 32 <= lane < 127:
            return f"{lane} {chr(lane)!r}"
        return str(lane)
    return f"{alias} [" + ", ".join(display(x) for x in lanes) + "]"


def bytes_summary(length, prefix):
    """Only the readable part of the view is passed to the preview."""
    import json
    shown = bytes(prefix).decode("ascii", errors="backslashreplace")
    return f"Bytes(len {length}) {json.dumps(shown)}" + ("…" if length > len(prefix) else "")
