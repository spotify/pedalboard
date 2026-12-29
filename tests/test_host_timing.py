# SPDX-License-Identifier: GPL-3.0-only
"""Inspect the actual VST3 process context. The output is data, not for playback."""

import os
import shutil
import subprocess
from pathlib import Path
from typing import NamedTuple

import numpy as np
import pytest

from pedalboard import VST3Plugin


@pytest.fixture(scope="session")
def timing_plugin(tmp_path_factory):
    source = Path(__file__).parent / "host_timing"
    required = os.getenv("PEDALBOARD_REQUIRE_TIMING_PROBE")
    missing = pytest.fail if required else pytest.skip
    if not (source.parents[1] / "JUCE/modules/juce_audio_processors").is_dir():
        missing("The timing probe needs the JUCE submodule")
    if not shutil.which("cmake"):
        missing("Building the timing probe requires CMake")
    build = tmp_path_factory.mktemp("host_timing")
    configure = ["cmake", "-S", source, "-B", build, "-DCMAKE_BUILD_TYPE=Release"]
    subprocess.run(configure, check=True)
    subprocess.run(["cmake", "--build", build, "--config", "Release"], check=True)
    return str(build / "HostTiming.vst3")


@pytest.fixture(params=["ClockEffect", "ClockInstrument"])
def plugin(timing_plugin, request):
    name = request.param
    return VST3Plugin(timing_plugin, plugin_name=name, initialization_timeout=0)


def render(plugin, rate=48000, size=256, duration=0.25, reset=True, call=False):
    process = plugin if call else plugin.process
    if plugin.is_instrument:
        midi = [(bytes([0x90, 60, 100]), 0.125)]
        return process(midi, duration, rate, buffer_size=size, reset=reset)
    audio = np.zeros((2, int(rate * duration)), np.float32)
    return process(audio, rate, buffer_size=size, reset=reset)


# The first samples of the left channel encode these fields in each block.
class Context(NamedTuple):
    bpm: np.ndarray
    rate: np.ndarray
    samples: np.ndarray
    ppq: np.ndarray
    bar: np.ndarray
    flags: np.ndarray
    numerator: np.ndarray
    denominator: np.ndarray
    fps: np.ndarray
    frame_flags: np.ndarray


def contexts(audio, size=256):
    width = len(Context._fields)
    starts = np.arange(0, audio.shape[1] - width + 1, size)
    return Context(*audio[0, starts[:, None] + np.arange(width)].T)


# Steinberg::Vst::ProcessContext::StatesAndFlags
PLAYING = 1 << 1
VALID = (1 << 9) | (1 << 10) | (1 << 11) | (1 << 13) | (1 << 14)


def check_context(c, bpm, rate):
    np.testing.assert_array_equal(c.bpm, 120 if bpm is None else bpm)
    np.testing.assert_array_equal(c.rate, rate)
    np.testing.assert_array_equal(c.numerator, 4)
    np.testing.assert_array_equal(c.denominator, 4)
    np.testing.assert_array_equal(c.fps, 30)
    np.testing.assert_array_equal(c.frame_flags, 0)
    np.testing.assert_array_equal(
        c.flags.astype(int) & (PLAYING | VALID),
        VALID if bpm is None else VALID | PLAYING,
    )
    if bpm is None:
        np.testing.assert_array_equal(c.samples, 0)
        np.testing.assert_array_equal(c.ppq, 0)
        np.testing.assert_array_equal(c.bar, 0)


def test_default_timing(plugin):
    for reset in (False, True, False):
        check_context(contexts(render(plugin, reset=reset)), None, 48000)
