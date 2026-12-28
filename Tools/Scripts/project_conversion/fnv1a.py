"""The hash that the engine gives a text (Types/Fnv1a.h)."""


def fnv1a64(text: bytes) -> int:
    value = 0xCBF29CE484222325
    for byte in text:
        value = (value ^ byte) * 0x100000001B3 & 0xFFFFFFFFFFFFFFFF
    return value
