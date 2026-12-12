"""The "Named" picker catalogue: showpieces by name, including ones with no Messier/NGC number."""
from __future__ import annotations

import ctypes as C

import pytest

from native import (DATA, LABEL_DSO, OverlayOpts, Scene, Target, W, H, port, separation)
from test_polar import camera, unit, wcs_from_orientation
from tools.data.dso import CATALOGUES, NAMED

pytestmark = pytest.mark.skipif(not (DATA / "DSO.BIN").exists(),
                                reason="data missing: run `astroml data all`")

NAMED_CAT = CATALOGUES["Named"]
CAT_COUNT = 7


@pytest.fixture(scope="module")
def lib():
    lib = port()
    assert lib.harness_open_files(str(DATA).encode())
    return lib


def lookup(lib, catalogue: int, number: int) -> tuple[int, Target]:
    target = Target()
    return lib.harness_lookup(catalogue, number, C.byref(target)), target


def test_picker_range_matches_the_list(lib):
    """astro_catalogue_max (C) bounds the picker; it must cover exactly the NAMED list."""
    top = (C.c_uint16 * (CAT_COUNT + 1)).in_dll(lib, "astro_catalogue_max")
    assert top[NAMED_CAT] == len(NAMED)
    assert lookup(lib, NAMED_CAT, len(NAMED) + 1)[0] == 0


def test_names_are_sorted_and_unique():
    labels = [label for label, _ in NAMED]
    assert labels == sorted(labels, key=str.lower)
    assert len(set(labels)) == len(labels)


@pytest.mark.parametrize("number", range(1, len(NAMED) + 1))
def test_every_named_object_resolves_to_its_source(lib, number):
    label, source = NAMED[number - 1]
    rc, target = lookup(lib, NAMED_CAT, number)
    assert rc == 1 and target.valid
    assert target.label.decode() == label  # the picker and HUD show the name

    # Same sky position as the object under its usual designation.
    usual = {"NGC": CATALOGUES["NGC"], "IC": CATALOGUES["IC"], "M": CATALOGUES["M"]}
    for prefix in ("NGC", "IC", "M"):
        if source.startswith(prefix) and source[len(prefix):].isdigit():
            rc, other = lookup(lib, usual[prefix], int(source[len(prefix):]))
            assert rc == 1
            assert (other.obj.ra, other.obj.dec) == (target.obj.ra, target.obj.dec)
            break


@pytest.mark.parametrize("number,ra,dec", [
    (15, 80.89, -69.76),   # Large Magellanic Cloud: no M/NGC/IC/C number at all
    (22, 13.19, -72.83),   # Small Magellanic Cloud (NGC 292)
    (6, 161.27, -59.87),   # Carina Nebula (NGC 3372)
])
def test_southern_showpieces(lib, number, ra, dec):
    rc, target = lookup(lib, NAMED_CAT, number)
    assert rc == 1
    assert separation(target.obj.ra / 1e4, target.obj.dec / 1e4, ra, dec) < 0.1


def test_lmc_overlay_label_is_its_name(lib):
    """Objects known only by name used to be labelled "?0" on solved frames."""
    rc, lmc = lookup(lib, NAMED_CAT, 15)
    assert rc == 1
    wcs = wcs_from_orientation(*camera(unit(lmc.obj.ra / 1e4, lmc.obj.dec / 1e4), 0),
                               focal_mm=50)
    scene = Scene()
    assert lib.harness_scene(C.byref(wcs), W, H, C.byref(OverlayOpts(0, 1, 0, 45, 90)), None,
                             C.byref(scene)) == 0
    labels = [scene.labels[i].text.decode() for i in range(scene.nlabels)
              if scene.labels[i].kind == LABEL_DSO]
    assert "Large Magellanic Cloud" in labels
    assert not any(text.startswith("?") or text.startswith("#") for text in labels)
