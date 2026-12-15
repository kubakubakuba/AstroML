"""Polar alignment geometry with a simulated camera rotating about a known mount axis."""
from __future__ import annotations

import ctypes as C
import datetime as dt
import math
import random

import numpy as np
import pytest

from native import (H, W, PolarAxis, PolarError, PolarMoves, PolePointer, Site, Wcs, separation,
                    sky_math)
from test_time_altaz import J2000, altaz_reference, precess_reference

SITE = (50.08, 14.42)  # Prague
WHEN = dt.datetime(2026, 11, 9, 21, 0)
SECONDS = int((WHEN - J2000).total_seconds())


def unit(ra: float, dec: float) -> np.ndarray:
    r, d = math.radians(ra), math.radians(dec)
    return np.array([math.cos(d) * math.cos(r), math.cos(d) * math.sin(r), math.sin(d)])


def radec(v: np.ndarray) -> tuple[float, float]:
    v = v / np.linalg.norm(v)
    return math.degrees(math.atan2(v[1], v[0])) % 360, math.degrees(math.asin(v[2]))


def rotation(axis: np.ndarray, angle_deg: float) -> np.ndarray:
    """Rodrigues rotation matrix."""
    a = axis / np.linalg.norm(axis)
    k = np.array([[0, -a[2], a[1]], [a[2], 0, -a[0]], [-a[1], a[0], 0]])
    t = math.radians(angle_deg)
    return np.eye(3) + math.sin(t) * k + (1 - math.cos(t)) * k @ k


def wcs_from_orientation(forward, right, up, focal_mm=135, sensor_mm=35.8) -> Wcs:
    """WCS of a camera looking along `forward`, image x along `right`, image y along -up."""
    ra0, dec0 = radec(forward)
    r, d = math.radians(ra0), math.radians(dec0)
    east = np.array([-math.sin(r), math.cos(r), 0.0])
    north = np.array([-math.sin(d) * math.cos(r), -math.sin(d) * math.sin(r), math.cos(d)])
    k = W * focal_mm / sensor_mm * math.pi / 180000 * (1 << 24)  # Q24 px per tangent mdeg
    w = Wcs()
    w.ra0, w.dec0 = round(ra0 * 1e4) % 3600000, round(dec0 * 1e4)
    w.m[0], w.m[1] = round(k * right @ east), round(k * right @ north)
    w.m[2], w.m[3] = round(-k * up @ east), round(-k * up @ north)
    w.t[0], w.t[1] = W // 2 * 65536, H // 2 * 65536
    return w


def camera(forward, roll_deg):
    f = forward / np.linalg.norm(forward)
    helper = np.array([0.0, 0.0, 1.0]) if abs(f[2]) < 0.9 else np.array([1.0, 0.0, 0.0])
    right = np.cross(f, helper)
    right /= np.linalg.norm(right)
    up = np.cross(right, f)
    turn = rotation(f, roll_deg)
    return f, turn @ right, turn @ up


def two_frames(axis, pointing_offset_deg, angle_deg, rng):
    """Camera near the axis, then the same camera turned about the axis."""
    ra_a, _ = radec(axis)
    tilt = rotation(np.cross(axis, unit(ra_a + 90, 0)), pointing_offset_deg)
    forward = tilt @ axis
    cam = camera(forward, rng.uniform(-180, 180))
    turn = rotation(axis, angle_deg)
    return (wcs_from_orientation(*cam),
            wcs_from_orientation(*(turn @ v for v in cam)))


@pytest.mark.parametrize("angle", [30, -45, 90])
def test_axis_recovered(angle):
    lib = sky_math()
    rng = random.Random(angle)
    for _ in range(10):
        # A mount axis within 2 degrees of the north pole, camera pointing 0.5-3 deg away.
        axis = unit(rng.uniform(0, 360), 90 - rng.uniform(0, 2))
        first, second = two_frames(axis, rng.uniform(0.5, 3), angle, rng)
        out = PolarAxis()
        assert lib.astro_polar_find_axis(C.byref(first), C.byref(second), W, H,
                                         C.byref(out)) == 0
        ra, dec = radec(axis)
        assert separation(out.axis_ra / 1e4, out.axis_dec / 1e4, ra, dec) < 0.01
        assert abs(abs(out.rotation / 1e4) - abs(angle)) < 0.05


def test_small_rotation_is_rejected():
    lib = sky_math()
    axis = unit(10, 89)
    first, second = two_frames(axis, 1.0, 8, random.Random(1))
    out = PolarAxis()
    assert lib.astro_polar_find_axis(C.byref(first), C.byref(second), W, H, C.byref(out)) == 1


def test_measure_reports_altitude_and_azimuth_error():
    lib = sky_math()
    lat, lon = SITE
    pole_ra, pole_dec = precess_reference(SECONDS, 0, 90, inverse=True)
    pole_alt, pole_az = altaz_reference(lat, lon, SECONDS, pole_ra, pole_dec)

    # An axis 0.3 degrees too high and 0.2 degrees (on sky) east of the pole.
    target_alt, target_az = pole_alt + 0.3, pole_az + 0.2 / math.cos(math.radians(pole_alt))
    axis = horizontal_to_j2000(lat, lon, SECONDS, target_alt, target_az)
    first, second = two_frames(axis, 1.5, 60, random.Random(7))

    found = PolarAxis()
    assert lib.astro_polar_find_axis(C.byref(first), C.byref(second), W, H,
                                     C.byref(found)) == 0
    err = PolarError()
    site = Site(round(lat * 1e4), round(lon * 1e4))
    assert lib.astro_polar_measure(C.byref(second), found.axis_x_q4, found.axis_y_q4,
                                   C.byref(site), SECONDS, C.byref(err)) == 0
    assert abs(err.altitude_error / 1e4 - 0.3) < 0.01
    assert abs(err.azimuth_error / 1e4 - 0.2) < 0.01
    assert abs(err.separation / 1e4 - math.hypot(0.3, 0.2)) < 0.01
    assert err.pole_projectable


def horizontal_to_j2000(lat, lon, seconds, alt, az) -> np.ndarray:
    """Inverse of altaz_reference (geometric), returned as a J2000 unit vector."""
    from test_time_altaz import gmst_reference
    la, a, z = map(math.radians, (lat, alt, az))
    dec = math.asin(math.sin(la) * math.sin(a) + math.cos(la) * math.cos(a) * math.cos(z))
    ha = math.atan2(-math.sin(z) * math.cos(a),
                    math.cos(la) * math.sin(a) - math.sin(la) * math.cos(a) * math.cos(z))
    ra_date = (gmst_reference(seconds) + lon - math.degrees(ha)) % 360
    ra, dec2000 = precess_reference(seconds, ra_date, math.degrees(dec), inverse=True)
    return unit(ra, dec2000)


# ---- southern hemisphere: Octans has no bright pole star, so it must work blind ----

SOUTH_SITE = (-33.87, 151.21)  # Sydney


@pytest.mark.parametrize("angle", [30, -60, 90])
def test_south_axis_recovered(angle):
    lib = sky_math()
    rng = random.Random(1000 + angle)
    for _ in range(10):
        axis = unit(rng.uniform(0, 360), -90 + rng.uniform(0, 2))
        first, second = two_frames(axis, rng.uniform(0.5, 3), angle, rng)
        out = PolarAxis()
        assert lib.astro_polar_find_axis(C.byref(first), C.byref(second), W, H,
                                         C.byref(out)) == 0
        ra, dec = radec(axis)
        assert out.axis_dec < 0
        assert separation(out.axis_ra / 1e4, out.axis_dec / 1e4, ra, dec) < 0.01
        assert abs(abs(out.rotation / 1e4) - abs(angle)) < 0.05


@pytest.mark.parametrize("d_alt,d_az", [(0.3, 0.2), (-0.5, -0.4), (0.1, -0.8)])
def test_south_measure_reports_altitude_and_azimuth_error(d_alt, d_az):
    """In the south the pole is at azimuth 180: "west" and "lower" must keep their meaning."""
    lib = sky_math()
    lat, lon = SOUTH_SITE
    pole_ra, pole_dec = precess_reference(SECONDS, 0, -90, inverse=True)
    pole_alt, pole_az = altaz_reference(lat, lon, SECONDS, pole_ra, pole_dec)
    assert abs(pole_az - 180) < 1 and abs(pole_alt + lat) < 0.5

    axis = horizontal_to_j2000(lat, lon, SECONDS, pole_alt + d_alt,
                               pole_az + d_az / math.cos(math.radians(pole_alt)))
    first, second = two_frames(axis, 1.5, 60, random.Random(11))
    found = PolarAxis()
    assert lib.astro_polar_find_axis(C.byref(first), C.byref(second), W, H,
                                     C.byref(found)) == 0
    err = PolarError()
    site = Site(round(lat * 1e4), round(lon * 1e4))
    assert lib.astro_polar_measure(C.byref(second), found.axis_x_q4, found.axis_y_q4,
                                   C.byref(site), SECONDS, C.byref(err)) == 0
    assert abs(err.altitude_error / 1e4 - d_alt) < 0.01
    assert abs(err.azimuth_error / 1e4 - d_az) < 0.01
    assert abs(err.separation / 1e4 - math.hypot(d_alt, d_az)) < 0.01


def test_south_without_site_uses_south_pole():
    """polar.c passes latitude -1 when only the axis' hemisphere is known."""
    lib = sky_math()
    pole_ra, pole_dec = precess_reference(SECONDS, 0, -90, inverse=True)
    axis = unit(pole_ra + 30, pole_dec + 0.4)
    first, second = two_frames(axis, 1.0, 45, random.Random(5))
    found = PolarAxis()
    assert lib.astro_polar_find_axis(C.byref(first), C.byref(second), W, H,
                                     C.byref(found)) == 0
    err = PolarError()
    assert lib.astro_polar_measure(C.byref(second), found.axis_x_q4, found.axis_y_q4,
                                   C.byref(Site(-1, 0)), SECONDS, C.byref(err)) == 0
    expected = separation(*radec(axis), pole_ra, pole_dec)
    assert 0.3 < expected < 0.5
    assert abs(err.separation / 1e4 - expected) < 0.01


# ---- pointing the way to the pole before frame A ----

def pole_of_date(north: bool) -> tuple[float, float]:
    return precess_reference(SECONDS, 0, 90 if north else -90, inverse=True)


def pointer(lib, wcs, north):
    out = PolePointer()
    assert lib.astro_polar_point_to_pole(C.byref(wcs), W, H, int(north), SECONDS,
                                         C.byref(out)) == 0
    return out


def pixel_of(wcs, ra, dec):
    x, y = C.c_int32(), C.c_int32()
    if not sky_math().astro_wcs_project(C.byref(wcs), round(ra * 1e4) % 3600000,
                                        round(dec * 1e4), C.byref(x), C.byref(y)):
        return None
    return x.value / 16, y.value / 16


@pytest.mark.parametrize("north", [True, False])
def test_pointer_marks_the_pole_in_frame(north):
    lib = sky_math()
    pra, pdec = pole_of_date(north)
    rng = random.Random(3)
    for _ in range(10):
        # 135 mm: the field is about 15 x 10 degrees, so 2 degrees off stays in frame.
        forward = rotation(np.cross(unit(pra, pdec), unit(pra + 90, 0)), 2.0) @ unit(pra, pdec)
        wcs = wcs_from_orientation(*camera(forward, rng.uniform(-180, 180)))
        out = pointer(lib, wcs, north)
        assert out.in_frame
        assert abs(out.separation / 1e4 - 2.0) < 0.01
        px, py = pixel_of(wcs, pra, pdec)
        assert math.hypot(out.tip_x_q4 / 16 - px, out.tip_y_q4 / 16 - py) < 0.5


@pytest.mark.parametrize("north", [True, False])
@pytest.mark.parametrize("away", [12.0, 40.0, 85.0, 120.0])
def test_pointer_points_towards_an_off_frame_pole(north, away):
    """The tip lies inside the image, and moving the camera a little along the arrow
    brings it closer to the pole. 85 and 120 degrees are too far to project at all."""
    lib = sky_math()
    pra, pdec = pole_of_date(north)
    pole = unit(pra, pdec)
    rng = random.Random(int(away) + north)
    for _ in range(10):
        side = unit(rng.uniform(0, 360), 0)
        side -= (side @ pole) * pole
        forward = rotation(np.cross(pole, side), away) @ pole
        wcs = wcs_from_orientation(*camera(forward, rng.uniform(-180, 180)))
        out = pointer(lib, wcs, north)
        assert not out.in_frame
        assert abs(out.separation / 1e4 - away) < 0.02
        tx, ty = out.tip_x_q4 / 16, out.tip_y_q4 / 16
        assert 0 <= tx < W and 0 <= ty < H
        assert min(tx, W - tx) < W / 16 + 1 or min(ty, H - ty) < H / 16 + 1  # at the edge

        # The sky under the tip is nearer the pole than the sky under the centre.
        ra_c, dec_c, ra_t, dec_t = (C.c_uint32(), C.c_int32(), C.c_uint32(), C.c_int32())
        assert lib.astro_wcs_unproject(C.byref(wcs), W * 8, H * 8, C.byref(ra_c), C.byref(dec_c))
        assert lib.astro_wcs_unproject(C.byref(wcs), out.tip_x_q4, out.tip_y_q4, C.byref(ra_t),
                                       C.byref(dec_t))
        to_pole_centre = separation(ra_c.value / 1e4, dec_c.value / 1e4, pra, pdec)
        to_pole_tip = separation(ra_t.value / 1e4, dec_t.value / 1e4, pra, pdec)
        assert to_pole_tip < to_pole_centre - 2.0


# ---- refraction: the solved sky is the refracted sky ----

def refraction_deg(alt_deg: float) -> float:
    """Bennett's formula, apparent altitude, standard conditions."""
    return 1 / math.tan(math.radians(alt_deg + 7.31 / (alt_deg + 4.4))) / 60


def lowering(lat, lon, seconds, direction: np.ndarray, angle_deg: float) -> np.ndarray:
    """Rotation that lowers points near `direction` by angle_deg in altitude."""
    zenith = horizontal_to_j2000(lat, lon, seconds, 90, 0)
    return rotation(np.cross(zenith, direction), angle_deg)


@pytest.mark.parametrize("lat,lon,north", [(-33.87, 151.21, False), (50.08, 14.42, True)])
def test_aligned_axis_points_at_the_refracted_pole(lat, lon, north):
    """A plate solve maps each pixel to the catalogue position of the star seen there, and
    refraction lifts what is seen, so the solved position at the axis pixel lies R below where
    the axis physically points. Aligning that position on the true pole therefore leaves the
    physical axis on the refracted (apparent) pole, which is where the stars near it appear to
    turn: right for an unguided tracker, and no extra correction is needed."""
    lib = sky_math()
    pole_ra, pole_dec = precess_reference(SECONDS, 0, 90 if north else -90, inverse=True)
    pole_alt, pole_az = altaz_reference(lat, lon, SECONDS, pole_ra, pole_dec)
    r = refraction_deg(pole_alt)
    assert 0.01 < r < 0.03  # 1.5' at Sydney (pole at 34 deg), 0.8' at Prague (50 deg)

    def solved(physical_axis):
        """Frames A and B as the solver reports them: physical orientation, lowered by R."""
        true_pole = unit(pole_ra, pole_dec)
        lower = lowering(lat, lon, SECONDS, true_pole, r)
        cam = camera(rotation(np.cross(physical_axis, unit(pole_ra + 90, 0)), 1.0) @
                     physical_axis, 20)
        turn = rotation(physical_axis, 50)
        return (wcs_from_orientation(*(lower @ v for v in cam)),
                wcs_from_orientation(*(lower @ turn @ v for v in cam)))

    def measured(physical_axis):
        first, second = solved(physical_axis)
        found = PolarAxis()
        assert lib.astro_polar_find_axis(C.byref(first), C.byref(second), W, H,
                                         C.byref(found)) == 0
        err = PolarError()
        site = Site(round(lat * 1e4), round(lon * 1e4))
        assert lib.astro_polar_measure(C.byref(second), found.axis_x_q4, found.axis_y_q4,
                                       C.byref(site), SECONDS, C.byref(err)) == 0
        return err

    # Physically on the refracted pole: reported as aligned.
    apparent_pole = horizontal_to_j2000(lat, lon, SECONDS, pole_alt + r, pole_az)
    err = measured(apparent_pole)
    assert err.separation / 1e4 < 0.002  # 7 arcsec
    # Physically on the true pole: told to raise the axis by R.
    err = measured(unit(pole_ra, pole_dec))
    assert abs(err.altitude_error / 1e4 + r) < 0.002
    assert abs(err.azimuth_error / 1e4) < 0.002


# ---- which knob, which way: the adjust screen's L-shaped guide ----

def mount_frames(site, d_alt, d_az, seed):
    """A mount axis d_alt above and d_az (on sky) right of the pole when facing it, a camera
    on it, frames A and B 60 degrees apart, and the found axis measured on frame B."""
    lib = sky_math()
    lat, lon = site
    north = lat >= 0
    pole_ra, pole_dec = precess_reference(SECONDS, 0, 90 if north else -90, inverse=True)
    pole_alt, pole_az = altaz_reference(lat, lon, SECONDS, pole_ra, pole_dec)
    axis = horizontal_to_j2000(lat, lon, SECONDS, pole_alt + d_alt,
                               pole_az + d_az / math.cos(math.radians(pole_alt)))
    rng = random.Random(seed)
    ra_a, _ = radec(axis)
    forward = rotation(np.cross(axis, unit(ra_a + 90, 0)), 1.5) @ axis
    cam = camera(forward, rng.uniform(-180, 180))
    turn = rotation(axis, 60)
    first = wcs_from_orientation(*cam)
    cam_b = tuple(turn @ v for v in cam)
    second = wcs_from_orientation(*cam_b)
    found = PolarAxis()
    assert lib.astro_polar_find_axis(C.byref(first), C.byref(second), W, H,
                                     C.byref(found)) == 0
    err = PolarError()
    s = Site(round(lat * 1e4), round(lon * 1e4))
    assert lib.astro_polar_measure(C.byref(second), found.axis_x_q4, found.axis_y_q4,
                                   C.byref(s), SECONDS, C.byref(err)) == 0
    moves = PolarMoves()
    assert lib.astro_polar_plan_moves(C.byref(second), found.axis_x_q4, found.axis_y_q4,
                                      C.byref(s), SECONDS, C.byref(err), C.byref(moves)) == 0
    return axis, cam_b, found, err, moves


SITES = {"north": SITE, "south": SOUTH_SITE}


@pytest.mark.parametrize("where", ["north", "south"])
@pytest.mark.parametrize("d_alt,d_az", [(0.3, 0.2), (-0.5, -0.4), (0.1, -0.8), (-0.6, 0.5)])
def test_knob_directions(where, d_alt, d_az):
    """Raise/lower and left/right (facing the pole) are the same rule at either pole; only the
    compass word flips: an axis right of the north pole is east of it, right of the south
    pole it is west."""
    *_, moves = mount_frames(SITES[where], d_alt, d_az, seed=3)
    assert moves.raise_ == (d_alt < 0)
    assert moves.turn_left == (d_az > 0)
    move_east = (d_az < 0) if where == "north" else (d_az > 0)
    assert moves.toward_east == move_east


@pytest.mark.parametrize("where", ["north", "south"])
@pytest.mark.parametrize("d_alt,d_az", [(0.3, 0.2), (-0.5, -0.4), (0.1, -0.8)])
def test_elbow_is_where_the_altitude_knob_takes_the_pole(where, d_alt, d_az):
    """Physically lower the whole mount (axis and camera) by d_alt about the horizontal line
    across the axis: the pole must then appear at the elbow."""
    lib = sky_math()
    lat, lon = SITES[where]
    axis, cam, found, err, moves = mount_frames(SITES[where], d_alt, d_az, seed=5)
    assert moves.has_elbow

    zenith = horizontal_to_j2000(lat, lon, SECONDS, 90, 0)
    hinge = np.cross(axis, zenith)  # rotating +angle about it raises the axis
    knob = rotation(hinge, -d_alt)
    moved = wcs_from_orientation(*(knob @ v for v in cam))
    pole = PolarError()
    s = Site(round(lat * 1e4), round(lon * 1e4))
    assert lib.astro_polar_measure(C.byref(moved), found.axis_x_q4, found.axis_y_q4,
                                   C.byref(s), SECONDS, C.byref(pole)) == 0
    assert abs(pole.altitude_error) < 100  # the knob move really fixed the altitude
    miss = math.hypot(pole.pole_x_q4 - moves.elbow_x_q4, pole.pole_y_q4 - moves.elbow_y_q4) / 16
    leg = math.hypot(err.pole_x_q4 - moves.elbow_x_q4, err.pole_y_q4 - moves.elbow_y_q4) / 16
    assert miss < 1.0, (miss, leg)
    px_per_degree = W * 135 / 35.8 * math.pi / 180  # wcs_from_orientation's default lens
    assert abs(leg - abs(d_alt) * px_per_degree) < 0.15 * abs(d_alt) * px_per_degree + 0.5
