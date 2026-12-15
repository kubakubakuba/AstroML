# SPDX-License-Identifier: GPL-2.0-only
"""astro_wrap_text: NotifyBox and the result view wrap long messages instead of running off screen."""
import ctypes as C

import pytest

import native

WIDTH_FN = C.CFUNCTYPE(C.c_int, C.c_char_p, C.c_void_p)


@pytest.fixture(scope="module")
def wrap():
    lib = native.port()
    lib.astro_wrap_text.argtypes = [C.c_char_p, C.c_int, WIDTH_FN, C.c_void_p, C.c_char_p, C.c_int]
    lib.astro_wrap_text.restype = C.c_int
    width = WIDTH_FN(lambda text, _: 10 * len(text))  # a 10 px monospace font

    def run(text: str, max_width: int, size: int = 128) -> tuple[str, int]:
        out = C.create_string_buffer(size)
        lines = lib.astro_wrap_text(text.encode(), max_width, width, None, out, size)
        return out.value.decode(), lines

    run.keep = width  # the callback must outlive the calls
    return run


def test_short_text_is_unchanged(wrap):
    assert wrap("Polar: A solved", 400) == ("Polar: A solved", 1)


def test_breaks_at_the_last_space_that_fits(wrap):
    text, lines = wrap("Polar: A solved. Rotate RA 30-90 deg, then capture B", 200)
    assert lines == 3
    assert text.split("\n") == ["Polar: A solved.", "Rotate RA 30-90 deg,", "then capture B"]
    assert all(10 * len(line) <= 200 for line in text.split("\n"))


def test_a_word_wider_than_the_line_stays_whole(wrap):
    assert wrap("a verylongwordindeed b", 50) == ("a\nverylongwordindeed\nb", 3)


def test_existing_line_breaks_are_kept(wrap):
    text, lines = wrap("Location set:\n-33.86 151.21 from IMG_0001.JPG", 200)
    assert text.split("\n")[0] == "Location set:"
    assert lines == 3
    assert all(10 * len(line) <= 200 for line in text.split("\n"))


def test_truncates_to_the_buffer(wrap):
    text, _ = wrap("one two three four", 1000, size=8)
    assert text == "one two"
