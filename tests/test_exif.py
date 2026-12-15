"""EXIF GPS reader: synthetic JPEG/CR2-style headers, both byte orders, and fuzzing."""
from __future__ import annotations

import ctypes as C
import datetime as dt
import subprocess

import pytest

from native import BUILD, CORE, REPO, Exif, sky_math
from tools.fixtures import exif_jpeg, exif_tiff

CAPTURE = dt.datetime(2026, 11, 9, 21, 14, 7)
UTC = dt.datetime(2026, 11, 9, 20, 14, 7)
PRAGUE = {"lat": 50.0755, "lon": 14.4378, "alt": 235, "utc": UTC}


def parse(data: bytes) -> tuple[int, Exif]:
    out = Exif()
    rc = sky_math().astro_exif_parse(data, len(data), C.byref(out))
    return rc, out


def as_datetime(d) -> dt.datetime:
    return dt.datetime(d.year, d.month, d.day, d.hour, d.minute, d.second)


@pytest.mark.parametrize("big_endian", [False, True])
@pytest.mark.parametrize("container", ["jpeg", "tiff"])
def test_gps_fix_and_times(container, big_endian):
    make = exif_jpeg if container == "jpeg" else exif_tiff
    rc, out = parse(make(CAPTURE, PRAGUE, big_endian))
    assert rc == 1
    assert out.has_capture_time and as_datetime(out.capture_local) == CAPTURE
    assert out.has_gps
    assert abs(out.latitude - 500755) <= 1 and abs(out.longitude - 144378) <= 1
    assert out.altitude_m == 235
    assert out.has_gps_time and as_datetime(out.gps_utc) == UTC


def test_southern_and_western_hemisphere():
    rc, out = parse(exif_jpeg(CAPTURE, {"lat": -33.8568, "lon": -70.6693, "alt": -12,
                                        "utc": UTC}))
    assert rc == 1 and out.has_gps
    assert abs(out.latitude + 338568) <= 1 and abs(out.longitude + 706693) <= 1
    assert out.altitude_m == -12


def test_photo_without_gps():
    rc, out = parse(exif_jpeg(CAPTURE, None))
    assert rc == 1 and out.has_capture_time and not out.has_gps and not out.has_gps_time


def test_not_an_image():
    for data in (b"", b"hello world", b"\xff\xd8\xff\xda\x00\x02", bytes(64)):
        assert parse(data)[0] == 0


HEAD_BYTES = 65536 + 64  # ASTRO_EXIF_HEAD_BYTES
WINDOW_BYTES = 4096      # ASTRO_EXIF_GPS_WINDOW_BYTES


def read_like_the_camera(data: bytes) -> Exif:
    """location.c: parse the head; without GPS there, follow IFD0's pointer and parse a
    window of the file at the GPS block."""
    lib = sky_math()
    head = data[:HEAD_BYTES]
    out = Exif()
    assert lib.astro_exif_parse(head, len(head), C.byref(out)) == 1
    offset = C.c_uint32()
    if not out.has_gps and lib.astro_exif_gps_beyond(head, len(head), C.byref(offset)):
        window = data[offset.value:offset.value + WINDOW_BYTES]
        lib.astro_exif_parse_gps_window(head, len(head), window, len(window), offset.value,
                                        C.byref(out))
    return out


@pytest.mark.parametrize("big_endian", [False, True])
@pytest.mark.parametrize("gps_at", [69724, HEAD_BYTES - 40, 300000])
def test_cr2_gps_block_past_the_head(big_endian, gps_at):
    """A real 6D CR2 had its GPS IFD at 69724, behind the maker notes: past the 64 KB head,
    which made "Read newest photo" report no GPS. Also a block straddling the head's end."""
    data = exif_tiff(CAPTURE, PRAGUE, big_endian, gps_at=gps_at)
    rc, head_only = parse(data[:HEAD_BYTES])
    assert rc == 1 and head_only.has_capture_time and not head_only.has_gps

    out = read_like_the_camera(data)
    assert out.has_gps
    assert abs(out.latitude - 500755) <= 1 and abs(out.longitude - 144378) <= 1
    assert out.altitude_m == 235
    assert out.has_gps_time and as_datetime(out.gps_utc) == UTC
    assert as_datetime(out.capture_local) == CAPTURE  # kept from the head


def test_no_gps_block_means_nothing_to_follow():
    data = exif_tiff(CAPTURE, None)
    offset = C.c_uint32()
    assert not sky_math().astro_exif_gps_beyond(data, len(data), C.byref(offset))
    assert not read_like_the_camera(data).has_gps


def test_jpeg_gps_is_never_followed_outside_app1():
    data = exif_jpeg(CAPTURE, PRAGUE)
    offset = C.c_uint32()
    assert not sky_math().astro_exif_gps_beyond(data, len(data), C.byref(offset))


def test_fuzzed_headers_never_read_out_of_bounds(tmp_path):
    seeds = []
    for i, data in enumerate((exif_jpeg(CAPTURE, PRAGUE), exif_tiff(CAPTURE, PRAGUE, True),
                              exif_tiff(CAPTURE, PRAGUE, gps_at=2000))):
        seed = tmp_path / f"seed{i}"
        seed.write_bytes(data)
        seeds.append(str(seed))
    exe = BUILD / "exif_fuzz"
    BUILD.mkdir(parents=True, exist_ok=True)
    subprocess.run(["gcc", "-std=gnu99", "-g", "-O1", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", f"-I{CORE}", "-o", str(exe),
                    str(REPO / "tests" / "harness" / "exif_fuzz.c"), str(CORE / "exif.c"),
                    str(CORE / "astro_time.c"), str(CORE / "sphere.c"),
                    str(CORE / "fixed_math.c")], check=True)
    result = subprocess.run([str(exe), "20000", *seeds], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr[-2000:]
    assert "parsed" in result.stdout
