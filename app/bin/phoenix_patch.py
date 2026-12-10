"""Patches a Linux arm64 Phoenix host in place: removes the account access gate and shows Experiments.

A port of DiscordPhoenixPatcher's src/native/host.ts and src/desktop/experiments/{settings,arm64}.ts,
limited to arm64 ELF, and produces the same bytes. The scan over the 190 MB of code runs in the
phoenix-refscan helper because Python is far too slow for it on the device.
"""

import mmap
import os
import struct
import subprocess
from dataclasses import dataclass, field

EXPERIMENTS = ["2026-11-phoenix-app-access", "2026-12-phoenix-app-access-desktop"]
TITLES = ["DESKTOP_EXPERIMENTS", "Build Overrides", "Developer Options"]
MAX_PANELS = 256
EM_AARCH64 = 0xB7
R_AARCH64_RELATIVE = 1027
# mov w0, #1; ret. Rust returns Some(true) as 1 in the low byte of the return register.
RETURN_TRUE = bytes([0x20, 0x00, 0x80, 0x52, 0xC0, 0x03, 0x5F, 0xD6])
LDR_UNSIGNED = 0xF9400000
# Native scan helper (src/refscan.c), installed next to this file.
REFSCAN = os.environ.get("PHOENIX_REFSCAN", os.path.join(os.path.dirname(os.path.abspath(__file__)), "phoenix-refscan"))


class MissingExperimentError(Exception):
    def __init__(self):
        super().__init__(f"Missing Phoenix host experiment {' or '.join(EXPERIMENTS)}.")


def u32(data, offset: int) -> int:
    return struct.unpack_from("<I", data, offset)[0]


def i32(data, offset: int) -> int:
    return struct.unpack_from("<i", data, offset)[0]


def u64(data, offset: int) -> int:
    return struct.unpack_from("<Q", data, offset)[0]


def signed(value: int, bits: int) -> int:
    value &= (1 << bits) - 1
    return value - (1 << bits) if value >> (bits - 1) else value


def occurrences(data, needle: bytes, start: int, end: int):
    """Offsets of every occurrence, overlapping ones included."""
    offset = data.find(needle, start, end)
    while offset >= 0:
        yield offset
        offset = data.find(needle, offset + 1, end)


@dataclass
class Section:
    """A mapped section: virtual address, file offset and size."""

    address: int
    offset: int
    size: int

    @property
    def end(self) -> int:
        return self.address + self.size


@dataclass
class Reference:
    start: int
    end: int
    target: int


@dataclass
class Elf:
    data: mmap.mmap
    path: str
    sections: dict[str, tuple[int, int, int, int, int]] = field(default_factory=dict)
    loads: list[tuple[int, int, int, bool]] = field(default_factory=list)
    relocation_tables: list[Section] = field(default_factory=list)

    @classmethod
    def read(cls, data: mmap.mmap, path: str) -> "Elf":
        if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1 or data[6] != 1:
            raise ValueError("Expected a little-endian ELF64 executable.")
        if struct.unpack_from("<H", data, 16)[0] != 3:
            raise ValueError("Expected a position-independent ELF executable.")
        if struct.unpack_from("<H", data, 18)[0] != EM_AARCH64:
            raise ValueError("Phoenix host ELF architecture does not match arm64-v8a.")
        elf = cls(data, path)
        table, stride, count = u64(data, 32), *struct.unpack_from("<HH", data, 54)
        cls._check_table(data, table, stride, count, 56)
        for header in range(table, table + stride * count, stride):
            if u32(data, header) != 1:
                continue
            flags = u32(data, header + 4)
            offset, address, size, memory_size = (u64(data, header + n) for n in (8, 16, 32, 40))
            if size > memory_size or offset + size > len(data):
                raise ValueError("Invalid ELF load segment.")
            if size:
                elf.loads.append((offset, address, size, bool(flags & 1)))

        table = u64(data, 40)
        stride, count, names_index = struct.unpack_from("<HHH", data, 58)
        if not table or not names_index or names_index >= count:
            raise ValueError("Phoenix host patching requires named ELF sections.")
        cls._check_table(data, table, stride, count, 64)
        headers = [table + index * stride for index in range(count)]

        def read_section(header: int):
            return (u32(data, header + 4), u32(data, header + 8), u64(data, header + 16),
                    u64(data, header + 24), u64(data, header + 32))

        names_type, _, _, names_offset, names_size = read_section(headers[names_index])
        if names_type != 3 or names_offset + names_size > len(data):
            raise ValueError("Invalid ELF section names.")
        names = data[names_offset : names_offset + names_size]
        for header in headers:
            start = u32(data, header)
            end = names.find(b"\0", start)
            if end < 0:
                raise ValueError("Invalid ELF section name.")
            elf.sections.setdefault(names[start:end].decode(), read_section(header))
        for kind, flags, address, offset, size in elf.sections.values():
            if kind == 0x60000002 and flags & 2 and size:
                raise ValueError("Android packed relocations are not supported in Linux builds.")
            if kind == 4 and flags & 2 and size:
                elf.relocation_tables.append(elf._mapped("relocations", address, offset, size, False))
        return elf

    @staticmethod
    def _check_table(data, table: int, stride: int, count: int, minimum: int) -> None:
        if table < 64 or stride < minimum or table + stride * count > len(data):
            raise ValueError("Invalid ELF header table.")

    def _mapped(self, name: str, address: int, offset: int, size: int, executable: bool) -> Section:
        for load_offset, load_address, load_size, load_executable in self.loads:
            delta = offset - load_offset
            if ((not executable or load_executable) and 0 <= delta <= load_size - size
                    and delta == address - load_address):
                if size:
                    return Section(address, offset, size)
        raise ValueError(f"ELF section {name} is outside its load mapping.")

    def section(self, name: str, executable: bool = False) -> Section:
        entry = self.sections.get(name)
        if entry is None or not entry[1] & 2 or entry[0] == 8:
            raise ValueError(f"Missing mapped ELF section {name}.")
        kind, flags, address, offset, size = entry
        if executable and (kind != 1 or not flags & 4):
            raise ValueError(f"ELF section {name} is not executable code.")
        return self._mapped(name, address, offset, size, executable)

    @property
    def data_segments(self) -> list[Section]:
        return [Section(address, offset, size) for offset, address, size, executable in self.loads if not executable]

    def relative_relocations_with_addends(self, addends) -> list[int]:
        """Addresses of R_AARCH64_RELATIVE relocations whose addend is in addends."""
        found = []
        for table in self.relocation_tables:
            if table.size % 24:
                raise ValueError("Invalid ELF64 RELA section size.")
            for addend in addends:
                needle = struct.pack("<Qq", R_AARCH64_RELATIVE, addend)
                for position in occurrences(self.data, needle, table.offset + 8, table.offset + table.size):
                    if (position - table.offset - 8) % 24 == 0:
                        found.append(u64(self.data, position - 8))
        return found


def unwind_function_lookup(elf: Elf, code: Section):
    data = elf.data
    table = elf.section(".eh_frame_hdr")
    # DWARF version 1 with a PC-relative frame pointer and data-relative signed table offsets.
    if table.size < 12 or data[table.offset : table.offset + 4] != b"\x01\x1b\x03\x3b":
        raise ValueError("Unsupported Phoenix host .eh_frame_hdr encoding.")
    count = u32(data, table.offset + 8)
    if count > (table.size - 12) / 8:
        raise ValueError("Truncated Phoenix host .eh_frame_hdr.")
    frame = elf.section(".eh_frame")

    def start_at(index: int) -> int:
        return table.address + i32(data, table.offset + 12 + index * 8)

    def end_at(index: int, start: int) -> int:
        address = table.address + i32(data, table.offset + 16 + index * 8)
        offset = address - frame.address
        if offset < 0 or offset > frame.size - 16:
            raise ValueError("Phoenix host function has no .eh_frame record.")
        record = frame.offset + offset
        size = u32(data, record)
        initial_location = address + 8 + i32(data, record + 8)
        length = i32(data, record + 12)
        if size < 12 or size > frame.size - offset - 4 or initial_location != start or length <= 0:
            raise ValueError("Unsupported Phoenix host .eh_frame function record.")
        return start + length

    def find(reference: Reference, patch_size: int = 0) -> tuple[int, int]:
        low, high = 0, count
        while low < high:
            middle = (low + high) // 2
            if start_at(middle) <= reference.start:
                low = middle + 1
            else:
                high = middle
        if low == 0:
            raise ValueError("Phoenix host experiment reference has no function boundary.")
        start = start_at(low - 1)
        end = end_at(low - 1, start)
        if start < code.address or end > code.end or reference.end > end or start + patch_size > end:
            raise ValueError("Phoenix host experiment reference is outside a patchable function.")
        return start, end

    return find


def pc_relative_address(instruction: int, pc: int) -> int:
    displacement = signed(((instruction >> 5) & 0x7FFFF) * 4 + ((instruction >> 29) & 3), 21)
    return pc - pc % 4096 + displacement * 4096 if instruction >> 31 else pc + displacement


def arm64_references(elf: "Elf", code: Section, slots) -> list[Reference]:
    """ADRP + ADD/LDR pairs in code that address one of slots (references.ts arm64References)."""
    if not slots:
        return []
    elf.data.flush()
    output = subprocess.run(
        [REFSCAN, elf.path, str(code.offset), str(code.size), str(code.address)],
        input="".join(f"{slot:x}\n" for slot in slots), capture_output=True, text=True, check=True,
    ).stdout
    return [Reference(*(int(value, 16) for value in line.split())) for line in output.splitlines()]


def experiment_slots(elf: Elf, rodata: Section, experiment: str) -> set[int]:
    data = elf.data
    name = experiment.encode()
    strings = {rodata.address + offset - rodata.offset
               for offset in occurrences(data, name, rodata.offset, rodata.offset + rodata.size)}
    if not strings:
        raise MissingExperimentError()

    # A Rust &str: an 8-byte pointer to the name followed by its 8-byte length.
    slots = set()
    segments = elf.data_segments
    for segment in segments:
        for string in strings:
            needle = struct.pack("<QQ", string, len(name))
            for offset in occurrences(data, needle, segment.offset, segment.offset + segment.size):
                if (segment.address + offset - segment.offset) % 8 == 0:
                    slots.add(segment.address + offset - segment.offset)

    def has_experiment_length(address: int) -> bool:
        for segment in segments:
            offset = address - segment.address
            if 0 <= offset <= segment.size - 16:
                position = segment.offset + offset
                if u32(data, position + 8) == len(name) and u32(data, position + 12) == 0:
                    return True
        return False

    # ELF64 RELA stores some pointers only as relocation addends.
    for address in elf.relative_relocations_with_addends(strings):
        if address % 8 == 0 and has_experiment_length(address):
            slots.add(address)
    if not slots:
        raise ValueError(f"Missing Phoenix host table for experiment {experiment}.")

    # Some builds reach the definition through a pointer table such as the GOT; follow one level.
    for address in elf.relative_relocations_with_addends(set(slots)):
        if address % 8 == 0:
            slots.add(address)
    return slots


def patch_gate(elf: Elf) -> list[int]:
    """Makes every access-gate experiment evaluator return true. Returns the patched file offsets."""
    code = elf.section(".text", True)
    rodata = elf.section(".rodata")
    find_range = unwind_function_lookup(elf, code)
    evaluators = set()
    present = False
    for experiment in EXPERIMENTS:
        try:
            slots = experiment_slots(elf, rodata, experiment)
        except MissingExperimentError:
            # Builds older than the experiment simply do not carry it.
            continue
        present = True
        for reference in arm64_references(elf, code, slots):
            evaluators.add(find_range(reference, len(RETURN_TRUE))[0] - code.address)
    if not present:
        raise MissingExperimentError()
    if not evaluators:
        raise ValueError(f"No Phoenix host function references {' or '.join(EXPERIMENTS)}.")
    offsets = sorted(code.offset + evaluator for evaluator in evaluators)
    for offset in offsets:
        elf.data[offset : offset + len(RETURN_TRUE)] = RETURN_TRUE
    return offsets


# Experiments settings entry (settings.ts and arm64.ts).


def matches(instruction: int, mask: int, opcode: int) -> bool:
    return (instruction ^ opcode) & mask == 0


def register(instruction: int, shift: int = 0) -> int:
    return (instruction >> shift) & 31


def immediate(instruction: int) -> int:
    return (instruction >> 10) & 0xFFF


def move_one(instruction: int):
    return register(instruction) if matches(instruction, 0xFFFFFFE0, 0x52800020) else None


@dataclass
class JumpTable:
    address: int
    branch_base: int
    entry_size: int
    scale: int
    end: int
    index: int
    written: list[int]
    known_one: int | None
    start: int = 0
    first_panel: int = 0
    count: int = 0


def read_jump_table(data, code: Section, offset: int) -> JumpTable | None:
    def read(at: int) -> int:
        return u32(data, code.offset + at)

    if offset > code.size - 32 or not matches(read(offset), 0x9F000000, 0x90000000):
        return None
    # ADRP/ADD locate the entries, ADR supplies the branch base, and the entry is scaled by four.
    page, add = read(offset), read(offset + 4)
    table = register(page)
    if not matches(add, 0xFFC003FF, 0x91000000 | (table << 5) | table):
        return None
    extra = read(offset + 8)
    bit_extract = matches(extra, 0xFFC00000, 0xD3400000)
    base_offset = offset + (12 if bit_extract else 8)
    base, load, add_offset = read(base_offset), read(base_offset + 4), read(base_offset + 8)
    target = register(base)
    index = register(load, 16)
    entry_size = 1 if matches(load, 0xFFE0FC00, 0x38606800) else 2 if matches(load, 0xFFE0FC00, 0x78607800) else 0
    if (not entry_size or not matches(base, 0x9F000000, 0x10000000) or register(load, 5) != table
            or table == index or target == table or target == index or register(load) == target
            or (bit_extract and register(extra) in (table, index))
            or not matches(add_offset, 0xFFFFFFFF, 0x8B000800 | (register(load) << 16) | (target << 5) | target)):
        return None
    known_one = move_one(read(base_offset + 12))
    branch = base_offset + (12 if known_one is None else 16)
    if not matches(read(branch), 0xFFFFFFFF, 0xD61F0000 | (target << 5)) or known_one == target:
        return None
    return JumpTable(
        address=pc_relative_address(page, code.address + offset) + immediate(add),
        branch_base=pc_relative_address(base, code.address + base_offset),
        entry_size=entry_size,
        scale=4,
        end=branch + 4,
        index=index,
        written=[table, target, register(load), *([register(extra)] if bit_extract else [])],
        known_one=known_one,
    )


def read_visibility_dispatch(data, code: Section, offset: int) -> JumpTable | None:
    table = read_jump_table(data, code, offset)
    if table is None or offset < 20:
        return None

    def read(at: int) -> int:
        return u32(data, code.offset + at)

    # SUB index, panel, #first; CMP index, #limit; B.HI default
    bit_extract = matches(read(offset - 4), 0xFFC00000, 0xD3400000)
    bounds = offset - (8 if bit_extract else 4)
    compare = read(bounds - 4)
    cset = matches(read(bounds - 8), 0xFFFF0FE0, 0x1A9F07E0)
    start = bounds - (12 if cset else 8)
    sub = read(start)
    if (not matches(read(bounds), 0xFF00001F, 0x54000008)
            or not matches(compare, 0xFFC003FF, 0x7100001F | (table.index << 5))
            or not matches(sub, 0xFFC0001F, 0x51000000 | table.index)
            or (cset and register(read(bounds - 8)) == table.index)
            or (bit_extract and register(read(offset - 4)) == table.index)):
        return None
    table.written = [table.index, *table.written]
    if cset:
        table.written.append(register(read(bounds - 8)))
    if bit_extract:
        table.written.append(register(read(offset - 4)))
    table.start, table.first_panel, table.count = start, immediate(sub), immediate(compare) + 1
    return table


def visible_target(data, code: Section, dispatch: JumpTable, function: tuple[int, int]):
    """Returns a predicate: does this jump target return true right away?"""

    def read(at: int) -> int:
        return u32(data, code.offset + at)

    known_one = dispatch.known_one
    first, end = function[0] - code.address, function[1] - code.address
    # A TBZ at function entry can enter the switch with an already initialized return register.
    for offset in (first, first + 4):
        if known_one is not None or offset + 8 > dispatch.start:
            break
        initialized = move_one(read(offset))
        branch = read(offset + 4)
        target = offset + 4 + signed(branch >> 5, 14) * 4
        if (initialized is not None and matches(branch, 0x7F000000, 0x36000000) and target == dispatch.start
                and initialized not in dispatch.written):
            known_one = initialized

    def returns_true(address: int) -> bool:
        offset = address - code.address
        if offset < first or offset > end - 4:
            return False
        initialized = move_one(read(offset))
        result = known_one if initialized is None else initialized
        if initialized is not None:
            offset += 4
        if result is None or result == 31 or offset > end - 4:
            return False
        branch = read(offset)
        outlined = matches(branch, 0xFC000000, 0x14000000)
        if outlined:
            offset += signed(branch, 26) * 4
        return (0 <= offset <= (code.size if outlined else end) - 8
                and read(offset) == 0x12000000 | (result << 5) and read(offset + 4) == 0xD65F03C0)

    return returns_true


def read_targets(data, rodata: Section, table: JumpTable, start: int, end: int, count: int = MAX_PANELS):
    if not rodata.address <= table.address < rodata.end:
        return None
    offset = table.address - rodata.address
    targets = []
    limit = min(offset + count * table.entry_size, rodata.size)
    entry = offset
    while entry + table.entry_size <= limit:
        position = rodata.offset + entry
        if table.entry_size == 1:
            displacement = data[position]
        elif table.entry_size == 2:
            displacement = struct.unpack_from("<H", data, position)[0]
        else:
            displacement = i32(data, position)
        target = table.branch_base + displacement * table.scale
        if target < start or target >= end:
            break
        targets.append(target)
        entry += table.entry_size
    return offset, targets


def find_title_table(elf: Elf, code: Section, rodata: Section, find_range):
    data = elf.data
    labels = [[rodata.address + offset - rodata.offset
               for offset in occurrences(data, title.encode(), rodata.offset, rodata.offset + rodata.size)]
              for title in TITLES]
    references = arm64_references(elf, code, {address for addresses in labels for address in addresses})
    candidates = []
    checked = set()
    for reference in references:
        if reference.target not in labels[0]:
            continue
        start, end = find_range(reference)
        if start in checked:
            continue
        checked.add(start)
        within = [other for other in references if other.start >= start and other.end <= end]
        branches = [[other for other in within if other.target in addresses] for addresses in labels]
        if any(not found for found in branches):
            continue
        first_title = min(other.start for other in within) - code.address
        for offset in range(start - code.address, first_title, 4):
            table = read_jump_table(data, code, offset)
            if table is None or table.end > first_title:
                continue
            entries = read_targets(data, rodata, table, code.address + table.end, end)
            if not entries or not entries[1]:
                continue
            targets = entries[1]

            def panel(found: list[Reference]) -> int:
                indices = set()
                for match in found:
                    earlier = [entry for entry in targets if entry <= match.start]
                    if not earlier:
                        indices.add(-1)
                        continue
                    target = max(earlier)
                    first_index = targets.index(target)
                    last_index = len(targets) - 1 - targets[::-1].index(target)
                    indices.add(first_index if first_index == last_index else -1)
                return indices.pop() if len(indices) == 1 else -1

            panels = [panel(found) for found in branches]
            if all(index >= 0 for index in panels) and len(set(panels)) == len(TITLES):
                candidates.append((table, panels))

    if len(candidates) == 1:
        return candidates[0]
    if not candidates and all(data.find(title, rodata.offset, rodata.offset + rodata.size) >= 0
                              for title in (b"devtools-experiments", b"settings-show-dev-tools")):
        raise ValueError(
            "This build puts Experiments inside Dev Tools. It has no supported standalone Experiments entry."
        )
    raise ValueError("Could not uniquely identify the Phoenix settings panel titles.")


def patch_experiments(elf: Elf) -> int:
    """Shows the Experiments settings entry. Returns the patched file offset."""
    data = elf.data
    code = elf.section(".text", True)
    rodata = elf.section(".rodata")
    find_range = unwind_function_lookup(elf, code)
    table, panels = find_title_table(elf, code, rodata, find_range)

    # Search after the title table. Its dispatch does not store a table length.
    nearby = {table.address + count * table.entry_size for count in range(max(panels) + 1, MAX_PANELS + 1)}
    candidates = []
    for reference in arm64_references(elf, code, nearby):
        dispatch = read_visibility_dispatch(data, code, reference.start - code.address)
        if dispatch is None or dispatch.address != reference.target or dispatch.count > MAX_PANELS:
            continue
        indices = [panel - dispatch.first_panel for panel in panels]
        if any(index < 0 or index >= dispatch.count for index in indices):
            continue
        function = find_range(Reference(code.address + dispatch.start, code.address + dispatch.end, 0))
        inline_table = code.address <= dispatch.address < code.end
        end = min(function[1], dispatch.address) if inline_table else function[1]
        entries = read_targets(data, rodata, dispatch, function[0], end, dispatch.count)
        if entries is None or len(entries[1]) != dispatch.count:
            continue
        base, targets = entries
        experiments, build_overrides, developer_options = indices
        returns_true = visible_target(data, code, dispatch, function)
        restricted = targets[build_overrides]
        if restricted != targets[developer_options] or returns_true(restricted):
            continue
        visible = list(dict.fromkeys(target for index, target in enumerate(targets)
                                     if index != experiments and returns_true(target)))
        if len(visible) == 1 and targets[experiments] in (restricted, visible[0]):
            offset = rodata.offset + base + experiments * dispatch.entry_size
            source = rodata.offset + base + targets.index(visible[0]) * dispatch.entry_size
            candidates.append((offset, source, dispatch.entry_size))

    if len(candidates) != 1:
        raise ValueError("Could not uniquely identify the Phoenix Experiments settings visibility entry.")
    offset, source, size = candidates[0]
    data[offset : offset + size] = data[source : source + size]
    return offset


def patch_file(path: str, experiments: bool = True) -> list[str]:
    """Patches the host executable at path in place. Returns warnings for optional patches that failed."""
    warnings = []
    with open(path, "r+b") as file, mmap.mmap(file.fileno(), 0) as data:
        elf = Elf.read(data, path)
        patch_gate(elf)
        if experiments:
            try:
                patch_experiments(elf)
            except ValueError as error:
                warnings.append(f"Could not enable Experiments. {error}")
        data.flush()
    return warnings


if __name__ == "__main__":
    import sys

    for warning in patch_file(sys.argv[1], experiments="--no-experiments" not in sys.argv):
        print(warning, file=sys.stderr)
