#!/usr/bin/env python3
"""Checks the FH4 tables of a linked DLL or EXE."""
import struct
import sys

from convert import TableError, decode, expect

HANDLER = "__CxxFrameHandler4"


class Image:
    def __init__(self, path):
        with open(path, "rb") as file:
            self.data = file.read()
        pe = struct.unpack_from("<I", self.data, 60)[0]
        section_count, optional_size = (struct.unpack_from("<H", self.data, pe + offset)[0] for offset in (6, 20))
        self.sections = []
        for index in range(section_count):
            fields = struct.unpack_from("<8sIIIIIIHHI", self.data, pe + 24 + optional_size + 40 * index)
            self.sections.append((fields[2], max(fields[1], fields[3]), fields[4], fields[9]))
        # .pdata
        rva, size = struct.unpack_from("<II", self.data, pe + 24 + 112 + 8 * 3)
        start = self.offset(rva)
        self.functions = [struct.unpack_from("<III", self.data, start + pos) for pos in range(0, size, 12)]

    def offset(self, rva):
        for start, size, file_offset, _ in self.sections:
            if start <= rva < start + size:
                return file_offset + rva - start
        raise TableError(f"address {rva:#x} is outside the image")

    def is_code(self, rva):
        return any(start <= rva < start + size and flags & 0x20000000 for start, size, _, flags in self.sections)

    def i32(self, pos):
        return struct.unpack_from("<i", self.data, pos)[0]

    def import_name(self, rva):
        pos = self.offset(rva)
        if self.data[pos:pos + 2] != b"\xff\x25":
            return None
        name = self.offset(self.i32(self.offset(rva + 6 + self.i32(pos + 2)))) + 2
        return self.data[name:self.data.index(b"\0", name)].decode()


def check_unwind_map(image, pos):
    count, pos = decode(image.data, pos)
    entries = {pos - 1}
    for _ in range(count):
        value, after = decode(image.data, pos)
        expect(pos - (value >> 2) in entries, "unwind entry goes to no earlier entry")
        entries.add(pos)
        if value & 3:
            expect(image.is_code(image.i32(after)), "unwind action is not code")
            after += 4
        if value & 3 in (1, 2):
            _, after = decode(image.data, after)
        pos = after
    return count


def check_try_map(image, pos, state_count, function_size, funclets):
    count, pos = decode(image.data, pos)
    for _ in range(count):
        low, pos = decode(image.data, pos)
        high, pos = decode(image.data, pos)
        catch_high, pos = decode(image.data, pos)
        expect(low <= high < catch_high < state_count, "try has states", low, high, catch_high)
        handler = image.offset(image.i32(pos))
        pos += 4
        handler_count, handler = decode(image.data, handler)
        expect(handler_count, "try has no catch")
        for _ in range(handler_count):
            header = image.data[handler]
            handler += 1
            expect(not header & 0xc8, "catch header is", hex(header))
            if header & 1:
                _, handler = decode(image.data, handler)
            if header & 2:
                image.offset(image.i32(handler))
                handler += 4
            if header & 4:
                _, handler = decode(image.data, handler)
            expect(image.i32(handler) in funclets, "catch does not start a function")
            handler += 4
            # only Microsoft's own libs have continuation addresses
            for _ in range(header >> 4 & 3):
                address, handler = decode(image.data, handler)
                expect(address < function_size, "catch continues outside its function")


def check_ip_map(image, pos, begin, end, state_count):
    count, pos = decode(image.data, pos)
    ip = begin
    for _ in range(count):
        delta, pos = decode(image.data, pos)
        state, pos = decode(image.data, pos)
        ip += delta
        expect(begin <= ip < end and state <= state_count, "IP map has state", state - 1, "at", hex(ip))


def check_image(path):
    image = Image(path)
    funclets = {function[0] for function in image.functions}
    names = {}
    checked = 0
    for begin, end, unwind in image.functions:
        pos = image.offset(unwind)
        if not image.data[pos] >> 3 & 3:
            continue
        handler = pos + 4 + 2 * (image.data[pos + 2] + 1 & ~1)
        rva = image.i32(handler)
        if rva not in names:
            names[rva] = image.import_name(rva)
        expect(names[rva] != "__CxxFrameHandler3", "function", hex(begin), "still has FH3 tables")
        if names[rva] != HANDLER:
            continue
        try:
            pos = image.offset(image.i32(handler + 4))
            header = image.data[pos]
            pos += 1
            expect(not header & 0x86, "header is", hex(header))
            state_count = 0
            if header & 0x08:
                state_count = check_unwind_map(image, image.offset(image.i32(pos)))
                pos += 4
            if header & 0x10:
                check_try_map(image, image.offset(image.i32(pos)), state_count, end - begin, funclets)
                pos += 4
            check_ip_map(image, image.offset(image.i32(pos)), begin, end, state_count)
        except (TableError, IndexError, struct.error) as error:
            raise TableError(f"function {begin:#x}: {error}") from None
        checked += 1
    expect(checked, "no function uses", HANDLER)
    return checked


if __name__ == "__main__":
    try:
        print(f"{check_image(sys.argv[1])} functions with valid FH4 tables")
    except TableError as error:
        sys.exit(f"{sys.argv[1]}: {error}")
