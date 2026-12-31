"""Rewrites the FH3 exception tables of a COFF object as FH4, see ehdata4_export.h in the MSVC headers."""
import bisect
import struct

FH3_MAGIC = 0x19930522
REL_ADDR32NB = 3
UNWIND_HANDLER_FLAGS = 3
MANY_RELOCATIONS = 0x01000000

IS_CATCH, HAS_UNWIND_MAP, HAS_TRY_MAP, EHS, NOEXCEPT = 0x01, 0x08, 0x10, 0x20, 0x40
# catch handler
HAS_ADJECTIVES, HAS_TYPE, HAS_CATCH_OBJECT = 0x01, 0x02, 0x04
UNWIND_CALLS_FUNCLET = 3


class TableError(Exception):
    pass


def expect(condition, *details):
    if not condition:
        raise TableError(" ".join(str(detail) for detail in details))


def encode(value):
    expect(0 <= value < 1 << 32, "integer out of range:", value)
    if value < 1 << 7:
        return bytes([value << 1])
    if value < 1 << 14:
        return struct.pack("<H", value << 2 | 1)
    if value < 1 << 21:
        return struct.pack("<I", value << 3 | 3)[:3]
    if value < 1 << 28:
        return struct.pack("<I", value << 4 | 7)
    return b"\x0f" + struct.pack("<I", value)


def decode(data, pos):
    first = data[pos]
    length = 1 if not first & 1 else 2 if not first & 2 else 3 if not first & 4 else 4 if not first & 8 else 5
    raw = int.from_bytes(data[pos:pos + length], "little")
    return (raw >> 8 if length == 5 else raw >> length), pos + length


class Symbol:
    def __init__(self, name, value, section, storage, aux_count):
        self.name, self.value, self.section = name, value, section
        self.storage, self.aux_count = storage, aux_count


class Section:
    def __init__(self, name, size, flags, data, relocations):
        self.name, self.size, self.flags = name, size, flags
        self.data, self.relocations = data, relocations  # (offset, symbol, type)

    def u32(self, pos):
        return struct.unpack_from("<I", self.data, pos)[0]

    def i32(self, pos):
        return struct.unpack_from("<i", self.data, pos)[0]


class CoffObject:
    def __init__(self, path):
        with open(path, "rb") as file:
            data = self.data = file.read()
        machine, section_count, _, symbols_at, self.symbol_count, optional_size, _ = \
            struct.unpack_from("<HHIIIHH", data)
        expect(machine == 0x8664 and optional_size == 0, path, "is not an x64 COFF object")
        self.symbol_table = data[symbols_at:symbols_at + 18 * self.symbol_count]
        self.strings = data[symbols_at + 18 * self.symbol_count:]
        self.symbols = {}
        index = 0
        while index < self.symbol_count:
            raw = self.symbol_table[18 * index:18 * index + 18]
            value, section, _, storage, aux_count = struct.unpack_from("<IhHBB", raw, 8)
            if raw[:4] == bytes(4):
                name = self.strings[struct.unpack_from("<I", raw, 4)[0]:].split(b"\0", 1)[0]
            else:
                name = raw[:8].rstrip(b"\0")
            self.symbols[index] = Symbol(name.decode(), value, section, storage, aux_count)
            index += 1 + aux_count
        self.sections = [self._read_section(20 + 40 * index) for index in range(section_count)]

    def _read_section(self, header):
        name, _, _, size, data_at, relocations_at, _, count, _, flags = \
            struct.unpack_from("<8sIIIIIIHHI", self.data, header)
        first = 0
        if flags & MANY_RELOCATIONS:
            # the first entry holds the real count
            count, first = struct.unpack_from("<I", self.data, relocations_at)[0], 1
        relocations = [struct.unpack_from("<IIH", self.data, relocations_at + 10 * index)
                       for index in range(first, count)]
        content = bytearray(self.data[data_at:data_at + size]) if data_at else None
        return Section(name.rstrip(b"\0").decode(), size, flags, content, relocations)

    def section(self, number):
        return self.sections[number - 1]

    def target(self, section, relocation):
        symbol = self.symbols[relocation[1]]
        return symbol.section, symbol.value + section.i32(relocation[0])

    def write(self, path):
        out = bytearray(self.data[:20 + 40 * len(self.sections)])
        for index, section in enumerate(self.sections):
            data_at = relocations_at = 0
            count = len(section.relocations)
            flags = section.flags & ~MANY_RELOCATIONS
            if section.data:
                out += bytes(-len(out) % 4)
                data_at = len(out)
                out += section.data
                section.size = len(section.data)
            if count:
                relocations_at = len(out)
                if count >= 0xffff:
                    out += struct.pack("<IIH", count + 1, 0, 0)
                    flags |= MANY_RELOCATIONS
                for relocation in section.relocations:
                    out += struct.pack("<IIH", *relocation)
            header = 20 + 40 * index
            struct.pack_into("<IIII", out, header + 16, section.size, data_at, relocations_at, 0)
            struct.pack_into("<HHI", out, header + 32, min(count, 0xffff), 0, flags)
        table = bytearray(self.symbol_table)
        for index, symbol in self.symbols.items():
            struct.pack_into("<I", table, 18 * index + 8, symbol.value)
            if symbol.storage == 3 and symbol.aux_count and symbol.value == 0 and symbol.section > 0:
                section = self.section(symbol.section)
                if symbol.name == section.name:
                    struct.pack_into("<IH", table, 18 * index + 18,
                                     section.size, min(len(section.relocations), 0xffff))
        struct.pack_into("<I", out, 8, len(out))
        with open(path, "wb") as file:
            file.write(out + table + self.strings)


class Fh3Function:

    def __init__(self, coff, symbol):
        self.name = symbol.name
        self.section = section = coff.section(symbol.section)
        self.start = start = symbol.value
        by_offset = {relocation[0]: relocation for relocation in section.relocations}

        def pointer(pos):
            relocation = by_offset.get(pos)
            if relocation is None:
                expect(section.u32(pos) == 0, self.name, "has a pointer without a relocation")
                return None
            expect(relocation[2] == REL_ADDR32NB, self.name, "has relocation type", relocation[2])
            return relocation[1], section.i32(pos), coff.target(section, relocation)

        def table(pos):
            found = pointer(pos)
            if found is None:
                return None
            expect(found[2][0] == symbol.section, self.name, "keeps a table in another section")
            return found[2][1]

        self.pointer = pointer
        magic, self.state_count, _, try_count, _, ip_count = struct.unpack_from("<6I", section.data, start)
        expect(magic == FH3_MAGIC, self.name, "has magic", hex(magic))
        expect(section.u32(start + 32) == 0, self.name, "has an exception specification")
        self.flags = section.u32(start + 36)
        unwind_map, try_map, ip_map = table(start + 8), table(start + 16), table(start + 24)

        self.unwind = [(section.i32(unwind_map + 8 * index), pointer(unwind_map + 8 * index + 4))
                       for index in range(self.state_count)]
        self.tries = []
        self.catch_frames = {}  # funclet offset in the code section -> dispFrame
        self.catch_states = {}  # funclet offset -> states inside that catch
        for index in range(try_count):
            low, high, catch_high, handler_count = struct.unpack_from("<4I", section.data, try_map + 20 * index)
            handlers_at = table(try_map + 20 * index + 16)
            handlers = []
            for pos in range(handlers_at, handlers_at + 20 * handler_count, 20):
                adjectives, catch_object, frame = section.u32(pos), section.i32(pos + 8), section.u32(pos + 16)
                funclet = pointer(pos + 12)
                expect(catch_object >= 0, self.name, "has a negative catch object offset")
                handlers.append((adjectives, pointer(pos + 4), catch_object, funclet))
                self.catch_frames[funclet[2][1]] = frame
                self.catch_states[funclet[2][1]] = (high + 1, catch_high + 1)
            self.tries.append((low, high, catch_high, handlers))

        ips = [(pointer(ip_map + 8 * index)[2], section.i32(ip_map + 8 * index + 4)) for index in range(ip_count)]
        self.code_section = ips[0][0][0]
        expect(all(target[0] == self.code_section for target, _ in ips), self.name, "spans code sections")
        self.ips = [target[1] for target, _ in ips]
        self.ip_states = [state for _, state in ips]
        expect(self.ips == sorted(self.ips), self.name, "has an unsorted IP map")

    def state_at(self, ip):
        index = bisect.bisect_right(self.ips, ip)
        return self.ip_states[index - 1] if index else -1


class Fh4Writer:
    # A catch funclet counts as its own function in FH4, so it only gets the
    # states and tries inside that catch, numbered from 0.

    def __init__(self, function, regions):
        # the main body first, then the catch funclets
        self.function, self.regions = function, regions
        self.block = bytearray()
        self.pointers = []  # (position, (symbol, addend) or a key of self.at)
        self.at = {}
        self.whole = (0, function.state_count)
        self.states = {begin: function.catch_states.get(begin, self.whole) for begin, _ in regions}
        self._write()

    def _pointer(self, target):
        self.pointers.append((len(self.block), target))
        self.block += bytes(4)

    def _unwind(self, states):
        low, high = states
        return [(to - low if to >= low else -1, action) for to, action in self.function.unwind[low:high]]

    def _tries(self, states):
        low, high = states
        if states == self.whole:
            return list(range(len(self.function.tries)))
        inside = []
        for index, (try_low, _, catch_high, _) in enumerate(self.function.tries):
            if low <= try_low and catch_high < high:
                inside.append(index)
            else:
                expect(catch_high < low or try_low >= high or (try_low < low and catch_high >= high - 1),
                       self.function.name, "has a try that is partly inside a catch")
        return inside

    def _needs_states(self, states):
        return bool(self._tries(states)) or any(action for _, action in self._unwind(states))

    def _state_at(self, begin, ip):
        low, high = self.states[begin]
        state = self.function.state_at(ip)
        expect(state < high, self.function.name, "has state", state, "outside its region")
        # below low it already left the catch
        return state - low if state >= low and self._needs_states((low, high)) else -1

    def _write(self):
        function = self.function
        for begin, _ in self.regions:
            states, frame = self.states[begin], function.catch_frames.get(begin)
            header = (0 if frame is None else IS_CATCH) | (EHS if function.flags & 1 else 0)
            if self._needs_states(states):
                header |= HAS_UNWIND_MAP
            if self._tries(states):
                header |= HAS_TRY_MAP
            if frame is None and function.flags & 4:
                # not on funclets, a try around the catch may still take the exception
                header |= NOEXCEPT
            self.at["info", begin] = len(self.block)
            self.block.append(header)
            if header & HAS_UNWIND_MAP:
                self._pointer(("unwind", states))
            if header & HAS_TRY_MAP:
                self._pointer(("tries", states))
            self._pointer(("ips", begin))
            if frame is not None:
                self.block += encode(frame)
        for states in dict.fromkeys(self.states.values()):
            if self._needs_states(states):
                self._write_unwind_map(states)
            if self._tries(states):
                self._write_try_map(states)
        for index, entry in enumerate(function.tries):
            self._write_handlers(index, entry[3])
        for begin, end in self.regions:
            self._write_ip_map(begin, end)

    def _write_unwind_map(self, states):
        entries = self._unwind(states)
        self.at["unwind", states] = len(self.block)
        self.block += encode(len(entries))
        before_first = len(self.block) - 1
        positions = []
        for to, action in entries:
            here = len(self.block)
            expect(to < len(positions), self.function.name, "unwinds to a later state")
            previous = positions[to] if to >= 0 else before_first
            positions.append(here)
            self.block += encode((here - previous) << 2 | (UNWIND_CALLS_FUNCLET if action else 0))
            if action:
                self._pointer(action[:2])

    def _write_try_map(self, states):
        tries = self._tries(states)
        self.at["tries", states] = len(self.block)
        self.block += encode(len(tries))
        for index in tries:
            for state in self.function.tries[index][:3]:
                self.block += encode(state - states[0])
            self._pointer(("handlers", index))

    def _write_handlers(self, index, handlers):
        self.at["handlers", index] = len(self.block)
        self.block += encode(len(handlers))
        for adjectives, type_info, catch_object, funclet in handlers:
            self.block.append((HAS_ADJECTIVES if adjectives else 0) | (HAS_TYPE if type_info else 0) |
                              (HAS_CATCH_OBJECT if catch_object else 0))
            if adjectives:
                self.block += encode(adjectives)
            if type_info:
                self._pointer(type_info[:2])
            if catch_object:
                self.block += encode(catch_object)
            self._pointer(funclet[:2])

    def _write_ip_map(self, begin, end):
        entries = []
        state = -1
        for ip in [begin] + sorted({ip for ip in self.function.ips if begin < ip < end}):
            if self._state_at(begin, ip) != state:
                state = self._state_at(begin, ip)
                entries.append((ip, state))
        self.at["ips", begin] = start = len(self.block)
        self.block += encode(len(entries))
        previous = begin
        for ip, state in entries:
            self.block += encode(ip - previous) + encode(state + 1)
            previous = ip
        self._compare_ip_map(start, begin, end)

    def _compare_ip_map(self, pos, begin, end):
        count, pos = decode(self.block, pos)
        ips, states, ip = [], [], begin
        for _ in range(count):
            delta, pos = decode(self.block, pos)
            state, pos = decode(self.block, pos)
            ip += delta
            ips.append(ip)
            states.append(state - 1)
        for ip in range(begin, end):
            index = bisect.bisect_right(ips, ip)
            expect((states[index - 1] if index else -1) == self._state_at(begin, ip),
                   self.function.name, "has a different state at", hex(ip))


def convert(coff):
    code_by_unwind_section = {}  # .xdata section -> [(code section, begin, end, unwind offset)]
    for section in coff.sections:
        if section.name != ".pdata":
            continue
        relocations = sorted(section.relocations)
        expect(len(relocations) % 3 == 0, ".pdata has an incomplete entry")
        for index in range(0, len(relocations), 3):
            (code, begin), (end_code, end), (unwind, offset) = \
                (coff.target(section, relocation) for relocation in relocations[index:index + 3])
            expect(code == end_code, ".pdata entry spans sections")
            code_by_unwind_section.setdefault(unwind, []).append((code, begin, end, offset))

    for symbol_index, symbol in list(coff.symbols.items()):
        if not symbol.name.startswith("$cppxdata$") or symbol.section <= 0:
            continue
        function = Fh3Function(coff, symbol)
        section, start = function.section, function.start
        in_section = [other for other in coff.symbols.values() if other.section == symbol.section]
        expect(sum(other.name.startswith("$cppxdata$") for other in in_section) == 1,
               symbol.name, "shares its section with another function")

        regions, info_pointers = [], {}
        for code, begin, end, offset in code_by_unwind_section[symbol.section]:
            if code != function.code_section or not section.data[offset] >> 3 & UNWIND_HANDLER_FLAGS:
                continue
            info_pointer = offset + 4 + 2 * (section.data[offset + 2] + 1 & ~1) + 4
            found = function.pointer(info_pointer)
            if found and found[2] == (symbol.section, start):
                regions.append((begin, end))
                info_pointers[begin] = info_pointer
        regions.sort(key=lambda region: region[0] in function.catch_frames)
        expect(len(regions) == 1 + len(function.catch_frames) and regions[0][0] not in function.catch_frames,
               symbol.name, "has", len(regions), "code regions and", len(function.catch_frames), "catches")

        writer = Fh4Writer(function, regions)
        section.data[start:] = writer.block
        for begin, info_pointer in info_pointers.items():
            struct.pack_into("<i", section.data, info_pointer, writer.at["info", begin])
        relocations = [relocation for relocation in section.relocations if relocation[0] < start]
        for pos, target in writer.pointers:
            target_symbol, addend = (symbol_index, writer.at[target]) if target in writer.at else target
            struct.pack_into("<i", section.data, start + pos, addend)
            relocations.append((start + pos, target_symbol, REL_ADDR32NB))
        section.relocations = sorted(relocations)
        for other in in_section:
            if other.value > start:
                expect(other.name.startswith("$"), other.name, "is inside the tables of", symbol.name)
                other.value = start

    old, new = b"\0__CxxFrameHandler3\0", b"\0__CxxFrameHandler4\0"
    expect(coff.strings.count(old) == 1, "__CxxFrameHandler3 is not in the string table once")
    coff.strings = coff.strings.replace(old, new)
