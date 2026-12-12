"""Tracking drift between two solved frames: RA (tracker speed) and Dec (polar alignment)."""
from __future__ import annotations

import ctypes as C
import math

import pytest

from native import H, W, Drift, sky_math
from test_polar import camera, unit, wcs_from_orientation

PHOTO_WIDTH = 5472  # 6D


def frame(ra, dec, roll=25.0, focal=135):
    return wcs_from_orientation(*camera(unit(ra, dec), roll), focal_mm=focal)


def measure(reference, now, elapsed):
    out = Drift()
    ok = sky_math().astro_drift_measure(C.byref(reference), C.byref(now), W, H, elapsed,
                                        PHOTO_WIDTH, C.byref(out))
    return ok, out


@pytest.mark.parametrize("dec", [-60.0, -85.0, 20.0])
@pytest.mark.parametrize("d_ra_sky,d_dec", [(18.0, -18.0), (0.0, 30.0), (-45.0, 0.0)])
def test_drift_rates_and_exposure_limit(dec, d_ra_sky, d_dec):
    """Centre moved by d_ra_sky (on-sky, east +) and d_dec arcsec over five minutes."""
    elapsed = 300
    ra = 100.0
    d_ra = d_ra_sky / 3600 / math.cos(math.radians(dec))
    ok, out = measure(frame(ra, dec), frame(ra + d_ra, dec + d_dec / 3600), elapsed)
    assert ok
    minutes = elapsed / 60
    assert abs(out.ra_rate_x10 / 10 - d_ra_sky / minutes) < 0.3
    assert abs(out.dec_rate_x10 / 10 - d_dec / minutes) < 0.3
    total = math.hypot(d_ra_sky, d_dec)
    assert abs(out.rate_x10 / 10 - total / minutes) < 0.3

    fov = 2 * math.degrees(math.atan(35.8 / (2 * 135)))
    scale = fov * 3600 / PHOTO_WIDTH  # arcsec per photo pixel, about 9.9
    assert abs(out.scale_x100 / 100 - scale) < 0.1
    assert abs(out.pixels_per_min_x10 / 10 - total / minutes / scale) < 0.1
    assert abs(out.seconds_per_pixel - elapsed * scale / total) <= 0.02 * elapsed * scale / total + 1


def test_perfect_tracking_has_no_limit():
    ok, out = measure(frame(40, -75), frame(40, -75), 600)
    assert ok and out.moved == 0 and out.seconds_per_pixel == 3600


def test_rejects_no_elapsed_time():
    assert measure(frame(40, -75), frame(40, -75), 0)[0] == 0
