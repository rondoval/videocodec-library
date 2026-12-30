# SPDX-License-Identifier: BSD-3-Clause
"""pisp.codec's job builder (pisp/src/job_*.c, under vamos): the registers and tiles it makes of a conversion.

Held against three things. pisp-jobs.json has what libpisp's convert example made of 73 conversions for each chip
version of the BCM2712 (the registers of the blocks that run, and the tiles); four of the D0's were run on a Pi 5 and
gave right pictures: 1080p to its own size as BGRX32 and BGR24 from 8 bits and as BGRX32 from 10, and to half its size. The specification's rules for tiles are checked on what the builder makes of other sizes, with and
without the downscaler. The colour matrices are worked out here from each standard's own constants."""
from __future__ import annotations

import json
import re
from fractions import Fraction
from pathlib import Path

import pytest

pytestmark = pytest.mark.logic

C0, D0 = 0x02252700, 0x02252701            # the version register of each chip (docs/firmware-facts.md)
COL8, COL10, I420 = 11, 24, 1              # VCF_NV12_COL128, VCF_NV12_10_COL128, VCF_I420
RGB24, BGR24, BGRA32, RGBA32, RGBX32, BGRX32 = 5, 6, 7, 8, 16, 17
BT601, BT709, JPEG, BT709_FULL, BT2020, BT2020_FULL = 1, 2, 3, 4, 5, 6
UNSUPPORTED, BADPARAM = -6, -4
JOBS = json.loads((Path(__file__).with_name("pisp-jobs.json")).read_text())
PER_RUN = 6                                # jobs a run of the program: the command line stays short
TILE_MAX, TILE_MIN, TILES_MAX = 640, 16, 64
CCM, CSC, DOWNSCALE, RESAMPLE, OUTPUT = 0x14C8, 0x171C, 0x175C, 0x176C, 0x18F4
BRANCH_STEP = {CSC: 0x20, DOWNSCALE: 8, RESAMPLE: 0xC4, OUTPUT: 0x1C}
UNUSED_TILE_BYTES = slice(20, 36)          # address offsets of blocks that do not run: libpisp fills them in


def col_stride(height: int) -> int:
    """Bytes from column to column of a decoder's frame: its 16-aligned rows and their chroma, 128 bytes each."""
    return (height + 15) // 16 * 16 * 3 // 2 * 128


def request(version, in_format, size, out_format, out_size, *, crop=None, colour=BT709, downscaler=0, stride=None,
            in_strides=None):
    """A job step's operands: struct pisp_request's members in order."""
    width, height = size
    x, y, w, h = crop or (0, 0, width, height)
    bytes_ = 3 if out_format in (RGB24, BGR24) else 4
    out_stride = stride if stride is not None else (out_size[0] * bytes_ + 63) // 64 * 64
    if in_strides is None:
        in_strides = (width + 63) // 64 * 64
        in_strides = (in_strides, in_strides // 2) if in_format == I420 else (col_stride(height),) * 2
    return (version, in_format, *in_strides, x, y, w, h, out_format, *out_size, out_stride, colour, downscaler)


def u16(tile: bytes, offset: int) -> int:
    return int.from_bytes(tile[offset:offset + 2], "little")


def u32(tile: bytes, offset: int) -> int:
    return int.from_bytes(tile[offset:offset + 4], "little")


class Job:
    """What the program printed of one job."""

    def __init__(self, operands, facts: dict[str, str]):
        self.operands = operands
        self.error = int(facts["error"])
        self.branch = int(facts.get("branch", 0))
        self.regs = {int(key[4:], 16): int(value, 16) for key, value in facts.items() if key.startswith("reg.")}
        count = int(facts.get("tiles", 0))
        self.tiles = [bytes.fromhex(facts[f"tile.{index}"]) for index in range(count)]
        if self.error == 0:
            assert len(self.regs) == int(facts["regs"]), "a register written twice"

    def reg(self, block: int, offset: int = 0) -> int:
        """A register of the job's output branch."""
        return self.regs[block + self.branch * BRANCH_STEP[block] + offset]

    def enabled(self, bit: int) -> bool:
        return bool(self.regs[0xB4] >> bit & 1)

    def matrix(self, base: int):
        """A matrix stage's rows and offsets as fractions; the identity when it is not written."""
        if base not in self.regs:
            return [[Fraction(int(r == c)) for c in range(3)] for r in range(3)], [Fraction(0)] * 3
        words = [self.regs[base + 4 * n] for n in range(8)]
        signed = lambda value, bits: value - (1 << bits) if value >> (bits - 1) else value
        coeffs = [signed(words[n // 2] >> (16 * (n % 2)) & 0xFFFF, 16) for n in range(9)]
        return ([[Fraction(coeffs[3 * r + c], 1024) for c in range(3)] for r in range(3)],
                [Fraction(signed(words[5 + r], 32), 1024) for r in range(3)])

    def colours(self):
        """Both matrix stages as one: the rows and offsets the output's three channels get."""
        m1, o1 = self.matrix(CCM)
        m2, o2 = self.matrix(CSC + self.branch * BRANCH_STEP[CSC]) if self.enabled(9 + self.branch) else self.matrix(0)
        rows = [[sum(m2[r][k] * m1[k][c] for k in range(3)) for c in range(3)] for r in range(3)]
        return rows, [sum(m2[r][k] * o1[k] for k in range(3)) + o2[r] for r in range(3)]


@pytest.fixture(scope="session")
def build(logic_program):
    """Build jobs: a list of requests in, a Job each out."""
    def run(requests):
        jobs = []
        for start in range(0, len(requests), PER_RUN):
            part = requests[start:start + PER_RUN]
            steps = logic_program("LogicPispJob").run(*("job=" + ",".join(str(n) for n in r) for r in part)).steps()
            assert len(steps) == len(part)
            jobs += [Job(r, facts) for r, facts in zip(part, steps)]
        return jobs
    return run


# ---- against libpisp's jobs ---------------------------------------------------------------------------------

def reference_request(name: str, pitch: int):
    width, height, bits, out_w, out_h, layout, chip = re.fullmatch(
        r"(\d+)x(\d+)-(\d+)bit-to-(\d+)x(\d+)-(\w+)\.(c0|d0)", name).groups()
    return request(C0 if chip == "c0" else D0, COL8 if bits == "8" else COL10, (int(width), int(height)),
                   BGR24 if layout == "bgr24" else BGRX32, (int(out_w), int(out_h)), stride=pitch)


def composed(regs: dict[int, int]):
    """A reference job's two matrix stages as one."""
    job = Job((), {"error": "0", "regs": str(len(regs)), **{f"reg.{o:04x}": f"{v:x}" for o, v in regs.items()}})
    return job.colours()


@pytest.mark.parametrize("chip", ["c0", "d0"])
def test_jobs_are_libpisps(build, chip):
    """Every register of a block that runs, and every tile, as libpisp's convert example makes them.

    Two things differ on purpose, both on the C0 alone. The block reads matrix offsets of 27 bits there, and
    libpisp gives it limited-range blue's, which needs more: the builder halves that row and doubles it in the
    branch's matrix, so both matrices are compared as one, and the branch's matrix runs where libpisp has it off."""
    names = sorted(name for name in JOBS if name.endswith(chip))
    assert len(names) == 73
    for name, job in zip(names, build([reference_request(name, JOBS[name]["pitch"]) for name in names])):
        want = {int(offset, 16): int(value, 16) for offset, value in JOBS[name]["regs"].items()}
        assert job.error == 0 and job.branch == 0, name
        matrices = set(range(CCM, CCM + 0x20, 4)) | set(range(CSC, CSC + 0x20, 4)) if chip == "c0" else set()
        differ = {f"{o:04x}": (f"{v:08x}", f"{want.get(o, 0):08x}") for o, v in job.regs.items()
                  if o not in matrices and o != 0xB4 and v != want.get(o, 0)}
        assert not differ, name
        assert {o for o, v in want.items() if v} - job.regs.keys() <= matrices, name
        if chip == "c0":
            assert job.regs[0xB4] == want[0xB4] | 1 << 9, name
            rows, offsets = job.colours()
            want_rows, want_offsets = composed(want)
            assert all(abs(a - b) <= Fraction(1, 512) for r, w in zip(rows, want_rows) for a, b in zip(r, w)), name
            assert all(abs(a - b) <= 1 for a, b in zip(offsets, want_offsets)), name
            assert all(-(1 << 26) <= o * 1024 < 1 << 26 for o in job.matrix(CCM)[1]), name
        else:
            assert job.regs[0xB4] == want[0xB4], name
        masked = lambda tile: tile[:UNUSED_TILE_BYTES.start] + tile[UNUSED_TILE_BYTES.stop:]
        assert [masked(t).hex() for t in job.tiles] == [masked(bytes.fromhex(t)).hex() for t in JOBS[name]["tiles"]], name


# ---- the specification's rules for tiles (7.3.2, 7.4, 7.5.40 to 7.5.45) -----------------------------------------

def input_place(in_format: int, strides, x: int, y: int):
    """Bytes from each plane's start to a pixel (5.2: the column formats; planes of rows)."""
    if in_format == I420:
        return y * strides[0] + x, y // 2 * strides[1] + x // 2
    samples = 96 if in_format == COL10 else 128
    assert in_format != COL10 or x % 3 == 0
    inside = x % samples * 4 // 3 if in_format == COL10 else x % samples
    return x // samples * strides[0] + y * 128 + inside, x // samples * strides[1] + y // 2 * 128 + inside


class Axis:
    """One direction of a tile, read from its record for the job's branch."""

    def __init__(self, tile: bytes, branch: int, horizontal: bool):
        pick = lambda x_field, y_field, per_branch=True: u16(tile, (x_field if horizontal else y_field)
                                                               + (2 * branch if per_branch else 0))
        self.in_offset = pick(12, 14, False)
        self.in_length = pick(16, 18, False)
        self.cut_start, self.cut_end = pick(52, 60), pick(56, 64)
        self.given = pick(92, 96)
        self.out_offset, self.out_length = pick(124, 128), pick(132, 136)
        self.down_phase = [u16(tile, (68 if horizontal else 80) + 2 * (2 * c + branch)) for c in range(3)]
        self.phase = [u16(tile, (100 if horizontal else 112) + 2 * (2 * c + branch)) for c in range(3)]
        self.kept = self.in_length - self.cut_start - self.cut_end


def check_axis(job: Job, axis: Axis, first: bool, last: bool, crop_offset: int, crop_length: int, out_size: int,
               horizontal: bool, what: str):
    """A tile's way through the branch in one direction: each block gets the pixels it needs, and no fewer than 16."""
    shift = 0 if horizontal else 16
    downscale, resample = job.enabled(12 + job.branch), job.enabled(15 + job.branch)
    # 16 pixels at every block; libpisp lets the tile that ends a row be narrower behind the input, and so does this
    narrow = horizontal and last
    assert axis.in_length >= TILE_MIN and (narrow or axis.kept >= TILE_MIN and axis.out_length >= TILE_MIN), what
    start = axis.in_offset + axis.cut_start - crop_offset        # where the branch's pixels start, in the part taken
    assert 0 <= start and start + axis.kept <= crop_length, what
    size, need_offset, need_length = crop_length, axis.out_offset, axis.out_length
    if resample:
        factor = job.reg(RESAMPLE) >> shift & 0xFFFF
        before = downscale and (job.reg(DOWNSCALE) >> shift & 0xFFFF)
        size = crop_length * 4096 // before if before else crop_length
        assert narrow or axis.given >= TILE_MIN, what
        need_offset = 0 if first else (axis.out_offset * factor >> 12) - 2      # two pixels before the first
        last_read = ((axis.out_offset + axis.out_length - 1) * factor >> 12) + 3  # three past the last
        assert need_offset >= 0, what
        assert need_offset + axis.given >= min(size, last_read + 1), what
        assert need_offset + axis.given <= size, what
        assert axis.phase == [(axis.out_offset * 16 * factor >> 12) % 16 * 256] * 3, what
        need_length = axis.given
    else:
        assert axis.phase == [0] * 3, what
    if downscale:
        factor = job.reg(DOWNSCALE) >> shift & 0xFFFF
        assert axis.given == need_length, what
        assert start == need_offset * factor >> 12, what
        assert start + axis.kept >= min(crop_length, -(-(need_offset + need_length) * factor // 4096)), what
        assert axis.down_phase == [0 if factor == 4096 else 4096 - (need_offset * factor & 4095)] * 3, what
    else:
        assert axis.down_phase == [0] * 3, what
        assert (start, axis.kept) == (need_offset, need_length), what
    assert not last or axis.out_offset + axis.out_length == out_size, what


def check_tiles(job: Job):
    """The tiles of a job against the specification."""
    (version, in_format, stride, stride2, x, y, width, height, out_format, out_w, out_h, out_stride, _, _) = job.operands
    what = f"{job.operands}"
    pairs = version == C0 and out_format not in (RGB24, BGR24)
    pixel = 2 if pairs else 3 if out_format in (RGB24, BGR24) else 4
    block_w = out_w * 2 - 1 if pairs else out_w
    assert job.reg(OUTPUT) == out_h << 16 | block_w, what
    assert 0 < len(job.tiles) <= TILES_MAX, what
    across = next(index for index, tile in enumerate(job.tiles) if tile[0] & 2) + 1
    down, rest = divmod(len(job.tiles), across)
    assert rest == 0, what
    other = 1 - job.branch
    next_x, next_y = 0, 0
    for index, tile in enumerate(job.tiles):
        column, row = index % across, index // across
        assert tile[0] == (column == 0) | (column == across - 1) << 1 | (row == 0) << 2 | (row == down - 1) << 3, what
        h, v = Axis(tile, job.branch, True), Axis(tile, job.branch, False)
        assert h.in_length <= TILE_MAX and h.in_offset + h.in_length <= x + width, what
        assert v.in_offset + v.in_length <= y + height and v.in_offset % 2 == 0, what
        place = input_place(in_format, (stride, stride2), h.in_offset, v.in_offset)
        assert (u32(tile, 4), u32(tile, 8)) == place and place[0] % 4 == 0 and place[1] % 4 == 0, what
        assert h.in_offset % 2 == 0 and (in_format != I420 or (h.in_offset // 2) % 4 == 0), what
        check_axis(job, h, column == 0, column == across - 1, x, width, block_w, True, what)
        check_axis(job, v, row == 0, row == down - 1, y, height, out_h, False, what)
        # the tiles join: left to right in a row, the rows top to bottom
        assert h.out_offset == (0 if column == 0 else next_x) and v.out_offset == next_y, what
        next_x = h.out_offset + h.out_length
        if column == across - 1:
            next_y = v.out_offset + v.out_length
        address = u32(tile, 140 + 4 * job.branch)
        assert address == v.out_offset * out_stride + h.out_offset * pixel and address % 16 == 0, what
        assert h.out_offset * pixel + h.out_length * pixel <= out_stride, what
        # nothing for the branch that is off, nor for a second plane
        assert u32(tile, 140 + 4 * other) == 0 and tile[148:156] == bytes(8), what
        assert all(u16(tile, field + 2 * other) == 0 for field in (52, 56, 60, 64, 92, 96, 124, 128, 132, 136)), what
    assert next_y == out_h, what


def halfway(size: int, target: int, downscaler: int) -> int:
    """What the downscaler leaves of a direction: all but the last halving, within its factors of 2 to 8."""
    return max((size + 7) // 8, min(target * 2, size // 2)) if downscaler and target * 2 < size else size


def resampler_reaches(operands) -> bool:
    """Whether the resampler's factors, both within a sixteenth and sixteen (libpisp's limits), do a job."""
    (version, _, _, _, _, _, width, height, out_format, out_w, out_h, _, _, downscaler) = operands
    if version == C0 and out_format not in (RGB24, BGR24):
        out_w = out_w * 2 - 1
    if downscaler and not (out_w * 2 < width or out_h * 2 < height):
        downscaler = 0
    factors = [(halfway(size, target, downscaler) - 1) * 4096 // (target - 1) for size, target in ((width, out_w), (height, out_h))]
    return all(256 <= factor < 65536 for factor in factors)


SIZES = [(1920, 1080), (1280, 720), (720, 576), (416, 240), (3840, 2160), (4096, 2304), (1918, 1078), (64, 64)]
TARGETS = [(1920, 1080), (1280, 720), (640, 360), (320, 180), (800, 600), (1024, 768), (160, 90), (2560, 1440),
           (3840, 2160), (640, 720), (1920, 270), (100, 100), (16, 16)]


def sweep(version: int, downscaler: int):
    requests = []
    for number, size in enumerate(SIZES):
        for target in TARGETS:
            in_format = (COL8, COL10, I420)[(number + target[0]) % 3]
            out_format = (BGR24, BGRX32, RGB24, RGBX32)[(number + target[1] // 2) % 4]
            requests.append(request(version, in_format, size, out_format, target, downscaler=downscaler))
    # parts of a frame, as a player's crop and a zoom give them
    requests += [request(version, COL8, (1920, 1088), BGRX32, target, crop=crop, downscaler=downscaler)
                 for target in ((1920, 1080), (1280, 720), (480, 270), (1920, 800))
                 for crop in ((0, 0, 1920, 1080), (0, 140, 1920, 800), (240, 0, 1440, 1080), (960, 540, 320, 180))]
    requests += [request(version, COL10, (1920, 1088), BGR24, target, crop=crop, downscaler=downscaler)
                 for target in ((1920, 1080), (400, 300)) for crop in ((0, 0, 1920, 1080), (246, 2, 1434, 1076))]
    return requests


@pytest.mark.parametrize("version", [C0, D0])
@pytest.mark.parametrize("downscaler", [0, 1])
def test_tiles_keep_the_specifications_rules(build, version, downscaler):
    """Other sizes, parts and formats, with the downscaler and without: every job that is built has tiles the
    block can work on, and the reductions libpisp's limits allow are built."""
    built = refused = 0
    for job in build(sweep(version, downscaler)):
        (_, _, _, _, _, _, width, height, _, out_w, out_h, *_) = job.operands
        if job.error == 0:
            check_tiles(job)
            built += 1
            reduced = out_w * 2 < width or out_h * 2 < height
            assert job.branch == (1 if downscaler and reduced else 0), job.operands
            assert job.enabled(12 + job.branch) == bool(downscaler and reduced), job.operands
            assert job.enabled(18 + job.branch) and not job.enabled(18 + 1 - job.branch), job.operands
        else:
            assert job.error == UNSUPPORTED, job.operands
            # only what the block cannot do: a factor past the resampler's, or 16 pixels across that need more
            # of the input than the widest tile holds
            assert not resampler_reaches(job.operands) or width > 30 * out_w, str(job.operands)
            refused += 1
    assert built >= 100 and refused <= (20 if downscaler else 24), (built, refused)


def test_the_downscaler_takes_what_the_resampler_should_not(build):
    """A reduction to less than half: the downscaler does all but the last halving, within its factors of 2 to 8."""
    cases = {(640, 360): (960, 540), (320, 180): (640, 360), (160, 90): (320, 180), (100, 100): (240, 200),
             (640, 720): (960, 1080), (1920, 270): (1920, 540)}
    jobs = build([request(D0, COL8, (1920, 1080), BGRX32, target, downscaler=1) for target in cases])
    for job, (target, (mid_w, mid_h)) in zip(jobs, cases.items()):
        assert job.error == 0 and job.branch == 1, target
        assert job.reg(DOWNSCALE) == 4096 * 1080 // mid_h << 16 | 4096 * 1920 // mid_w, target
        assert job.reg(DOWNSCALE, 4) == 4096 * mid_h // 1080 << 16 | 4096 * mid_w // 1920, target
        assert job.enabled(15 + 1) == ((mid_w, mid_h) != target), target
        if (mid_w, mid_h) != target:
            assert job.reg(RESAMPLE) == (mid_h - 1) * 4096 // (target[1] - 1) << 16 | (mid_w - 1) * 4096 // (target[0] - 1)


# ---- the resampler's filter ------------------------------------------------------------------------------------

def filter_of(job: Job):
    words = [job.reg(RESAMPLE, 4 + 4 * n) for n in range(48)]
    signed = lambda value: value - 65536 if value & 0x8000 else value
    flat = [signed(words[n // 2] >> (16 * (n % 2)) & 0xFFFF) for n in range(96)]
    return [flat[6 * phase:6 * phase + 6] for phase in range(16)]


def test_a_reduction_past_two_averages(build):
    """Past 2.1 to 1, the same both ways: each phase's coefficients are the share of each input pixel in the span
    an output pixel covers, exact (libpisp's floating point rounds some of them one lower)."""
    job, kept = build([request(D0, COL8, (1920, 1080), BGR24, (640, 360)),
                       request(D0, COL8, (1920, 1080), BGR24, (1280, 720))])
    span = Fraction(1919, 639)
    for phase, row in enumerate(filter_of(job)):
        left = span - (1 - Fraction(phase, 16))
        want = [int((1024 - 64 * phase) / span)]
        for _ in range(-(-span.numerator // span.denominator)):
            share = min(Fraction(1), left)
            want.append(int(share * 1024 / span))
            left -= share
        assert row == (want + [0] * 6)[:6], phase
        assert 1024 - 6 <= sum(row) <= 1024, phase
    assert filter_of(kept)[8] == [0, -64, 576, 576, -64, 0]      # 1.5 to 1: Lanczos 2


def test_the_filter_follows_the_factor(build):
    """Enlarging to twice and more, around the same size, and reducing unevenly: libpisp's three tables."""
    jobs = build([request(D0, COL8, (416, 240), BGR24, (1920, 1080)), request(D0, COL8, (720, 576), BGR24, (1280, 720)),
                  request(D0, COL8, (1920, 1080), BGR24, (640, 720))])
    assert [filter_of(job)[8] for job in jobs] == [[25, -139, 626, 626, -139, 25], [0, -64, 576, 576, -64, 0],
                                                   [0, -36, 548, 548, -36, 0]]
    assert all(sum(row) == 1024 for job in jobs for row in filter_of(job))


# ---- colours ------------------------------------------------------------------------------------------------------

STANDARDS = {BT601: (0.299, 0.114, False), BT709: (0.2126, 0.0722, False), JPEG: (0.299, 0.114, True),
             BT709_FULL: (0.2126, 0.0722, True), BT2020: (0.2627, 0.0593, False), BT2020_FULL: (0.2627, 0.0593, True)}


def standard_matrix(kr: float, kb: float, full: bool):
    """R, G and B from Y, Cb and Cr of 16 bits, by the standard's luma weights and range."""
    kg = 1 - kr - kb
    luma, chroma, black = (1, 1, 0) if full else (255 / 219, 255 / 224, 16 * 256)
    rows = [[luma, 0, 2 * (1 - kr) * chroma],
            [luma, -2 * (1 - kb) * kb / kg * chroma, -2 * (1 - kr) * kr / kg * chroma],
            [luma, 2 * (1 - kb) * chroma, 0]]
    return rows, [-(row[0] * black + (row[1] + row[2]) * 32768) for row in rows]


@pytest.mark.parametrize("version", [C0, D0])
@pytest.mark.parametrize("out_format, order", [(RGB24, (0, 1, 2)), (BGR24, (2, 1, 0)), (RGBX32, (0, 1, 2)),
                                               (BGRX32, (2, 1, 0))])
def test_colours_are_the_standards(build, version, out_format, order):
    """Each colour space's matrix, in the order the format writes its bytes; on the C0's way to four bytes a pixel
    the first two swapped for the 4:2:2 output that carries them, and half a step added to round."""
    jobs = build([request(version, COL8, (1280, 720), out_format, (1280, 720), colour=colour) for colour in STANDARDS])
    pairs = version == C0 and out_format in (RGBX32, BGRX32)
    for job, (colour, standard) in zip(jobs, STANDARDS.items()):
        rows, offsets = job.colours()
        want_rows, want_offsets = standard_matrix(*standard)
        for byte, channel in enumerate(order):
            place = (1, 0, 2)[byte] if pairs else byte
            assert rows[place] == pytest.approx(want_rows[channel], abs=2.5 / 1024), (colour, byte)
            assert float(offsets[place]) == pytest.approx(want_offsets[channel] + (128 if pairs else 0), abs=40), (colour, byte)
        if version == C0:
            assert all(-(1 << 26) <= o * 1024 < 1 << 26 for o in job.matrix(CCM)[1]), colour
        else:
            assert not job.enabled(9), colour


def test_an_unknown_colour_space_is_full_range_bt601(build):
    unknown, jpeg = build([request(D0, COL8, (1280, 720), BGR24, (1280, 720), colour=colour) for colour in (0, JPEG)])
    assert unknown.error == 0 and unknown.regs == jpeg.regs


# ---- formats and refusals -------------------------------------------------------------------------------------------

def mask(*formats: int) -> int:
    return sum(1 << f for f in formats)


def test_formats_by_version(logic_program):
    """The D0 writes every format; the C0 none with alpha, as its fourth byte is no 255. A version not known: none."""
    steps = logic_program("LogicPispJob").run(f"formats={C0}", f"formats={D0}", f"formats={D0 + 1}",
                                              f"formats={D0 + 16}").steps()
    assert [s["known"] for s in steps] == ["yes", "yes", "no", "no"]
    assert {int(s["reads"]) for s in steps} == {mask(COL8, COL10, I420)}
    plain = mask(RGB24, BGR24, RGBX32, BGRX32)
    assert [int(s["writes"]) for s in steps] == [plain, plain | mask(BGRA32, RGBA32), 0, 0]


def test_format_registers(build):
    """The input and output formats as the block's registers name them, and the fourth byte 255 only for alpha."""
    jobs = build([request(D0, COL8, (1280, 720), BGR24, (1280, 720)), request(D0, COL10, (1280, 720), BGRX32, (1280, 720)),
                  request(D0, I420, (1280, 720), BGRA32, (1280, 720)), request(C0, COL8, (1280, 720), BGRX32, (1280, 720))])
    assert [(job.regs[0xC0], job.reg(OUTPUT, 4)) for job in jobs] == [
        (0x60000210, 0x40000000), (0x60000211, 0x40100000), (0x40000220, 0x40300000), (0x60000210, 0x40001100)]
    assert [job.regs[0xB0] for job in jobs] == [0] * 4
    assert [job.reg(OUTPUT, 0x14) for job in jobs] == [0xFFFF0000] * 4


def test_what_is_refused(build):
    """A format the chip does not write, a version not known, and sizes and strides the block cannot take."""
    good = dict(version=D0, in_format=COL8, size=(1280, 720), out_format=BGRX32, out_size=(1280, 720))
    cases = [
        (UNSUPPORTED, dict(good, version=C0, out_format=BGRA32)),
        (UNSUPPORTED, dict(good, version=D0 + 1)),
        (UNSUPPORTED, dict(good, out_format=4)),                      # RGB16
        (UNSUPPORTED, dict(good, in_format=3)),                       # NV12 in rows
        (UNSUPPORTED, dict(good, out_size=(64, 36))),                 # 20 to 1 without the downscaler
        (BADPARAM, dict(good, crop=(1, 0, 1278, 720))),
        (BADPARAM, dict(good, crop=(0, 0, 1280, 719))),
        (BADPARAM, dict(good, crop=(0, 0, 14, 720))),
        (BADPARAM, dict(good, out_size=(8, 720))),
        (BADPARAM, dict(good, stride=5112)),                          # no multiple of 16
        (BADPARAM, dict(good, stride=5136)),                          # one of 16, none of 64
        (BADPARAM, dict(good, stride=4096)),                          # shorter than a row
        (BADPARAM, dict(good, in_strides=(138304, 138240))),          # columns not on 128 bytes
        (BADPARAM, dict(good, in_format=I420, in_strides=(1288, 644))),
        (0, good),
    ]
    jobs = build([request(c.pop("version"), c.pop("in_format"), c.pop("size"), c.pop("out_format"), c.pop("out_size"), **c)
                  for _, c in ((e, dict(c)) for e, c in cases)])
    assert [job.error for job in jobs] == [error for error, _ in cases]
