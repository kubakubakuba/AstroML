"""Polar alignment end to end on rendered frames: detection -> blind solve -> axis -> error.

The same frames (`astroml fixtures polar`) drive `Developer > Polar replay` in QEMU.
"""
from __future__ import annotations

import ctypes as C
import datetime as dt

import pytest

from native import (DATA, MAX_STARS, H, W, PolarAxis, PolarError, PolePointer, Site, SkySolution,
                    Star, port_instance, separation, sky_math)
from test_time_altaz import J2000, precess_reference
from tools.fixtures import (offset_axis, pole_of_date, polar_frames, render_liveview,
                            render_star_field)

pytestmark = pytest.mark.skipif(not (DATA / "SKY.DIR").exists(),
                                reason="data missing: run `astroml data all`")

WHEN = dt.datetime(2026, 12, 13, 12, 0)
SECONDS = int((WHEN - J2000).total_seconds())


@pytest.fixture(scope="module")
def lib():
    lib = port_instance("polar_pipeline")
    assert lib.harness_open_sky(str(DATA).encode(), b"SKY") == 0
    lib.harness_detect.argtypes = [C.c_char_p, C.c_int, C.c_int, C.c_int, C.POINTER(Star),
                                   C.c_int]
    return lib


def solve(lib, pointing, focal, realistic=False, seed=1):
    ra, dec, roll = pointing
    image = (render_liveview(DATA / "STARS.BIN", ra, dec, roll, focal, seed=seed) if realistic
             else render_star_field(DATA / "STARS.BIN", ra, dec, roll, focal, maglim=7.0))
    buffer = C.create_string_buffer(image.tobytes(), W * H)
    stars = (Star * MAX_STARS)()
    count = lib.harness_detect(buffer, W, H, W, stars, MAX_STARS)
    assert count >= 8
    solution = SkySolution()
    assert lib.harness_solve(stars, count, W, H, None, C.byref(solution)) == 1
    assert separation(solution.ra / 1e4, solution.dec / 1e4, ra, dec) < 0.05
    return solution


@pytest.mark.parametrize("north", [True, False])
def test_fixture_pole_of_date_matches_reference(north):
    ra, dec = pole_of_date(WHEN, north)
    ref_ra, ref_dec = precess_reference(SECONDS, 0, 90 if north else -90, inverse=True)
    assert separation(ra, dec, ref_ra, ref_dec) < 0.0005


@pytest.mark.parametrize("north,focal,error,angle,turn,realistic", [
    (False, 135, 0.5, 30, 50, False),   # the Octans case
    (False, 85, 1.5, 200, -40, False),
    (False, 200, 0.2, 120, 70, False),
    (True, 135, 0.8, 300, 45, False),
    (False, 135, 0.5, 30, 50, True),    # Octans in Live View-style frames (6D, 135 mm f/2)
    (False, 135, 2.0, 250, -60, True),
])
def test_rendered_polar_alignment(lib, north, focal, error, angle, turn, realistic):
    axis = offset_axis(*pole_of_date(WHEN, north), error, angle)
    a, b = polar_frames(*axis, 2.0, turn, 20.0, focal)
    first = solve(lib, a, focal, realistic, seed=11).wcs
    second = solve(lib, b, focal, realistic, seed=12).wcs

    math_lib = sky_math()
    found = PolarAxis()
    assert math_lib.astro_polar_find_axis(C.byref(first), C.byref(second), W, H,
                                          C.byref(found)) == 0
    assert separation(found.axis_ra / 1e4, found.axis_dec / 1e4, *axis) < 0.03
    assert abs(abs(found.rotation / 1e4) - abs(turn)) < 0.3

    # No location: polar.c passes only the hemisphere, from the axis' declination.
    err = PolarError()
    site = Site(1 if found.axis_dec >= 0 else -1, 0)
    assert math_lib.astro_polar_measure(C.byref(second), found.axis_x_q4, found.axis_y_q4,
                                        C.byref(site), SECONDS, C.byref(err)) == 0
    assert abs(err.separation / 1e4 - error) < 0.03

    # Find the pole from frame A: the camera is about 2 degrees from it.
    pointer = PolePointer()
    assert math_lib.astro_polar_point_to_pole(C.byref(first), W, H, int(north), SECONDS,
                                              C.byref(pointer)) == 0
    assert 0.5 < pointer.separation / 1e4 < 4.5
