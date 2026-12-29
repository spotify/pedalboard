# SPDX-License-Identifier: GPL-3.0-only
"""Inspect the actual VST3 process context. The output is data, not for playback."""

import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from threading import Barrier
from typing import NamedTuple

import numpy as np
import pytest

from pedalboard import Pedalboard, VST3Plugin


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


@pytest.mark.parametrize("rate,size", [(44100, 127), (48000, 512)])
@pytest.mark.parametrize("bpm", [60, 120, 180])
def test_host_bpm(plugin, rate, size, bpm):
    plugin.set_host_bpm(bpm)
    audio = render(plugin, rate, size, duration=2)
    assert audio.shape == (2, rate * 2)
    c = contexts(audio, size)
    check_context(c, bpm, rate)
    starts = np.arange(len(c.bpm)) * size
    np.testing.assert_array_equal(c.samples, starts)
    beats = starts * bpm / (60 * rate)
    np.testing.assert_allclose(c.ppq, beats, atol=1e-6)
    np.testing.assert_array_equal(c.bar, 4 * (beats // 4))
    np.testing.assert_array_equal(
        np.flatnonzero(audio[1] % 2), np.arange(0, rate * 2, rate * 60 // bpm)
    )
    np.testing.assert_array_equal(
        np.flatnonzero(audio[1] >= 2),
        [int(rate * 0.125)] if plugin.is_instrument else [],
    )
    called = render(plugin, rate, size, duration=2, call=True)
    np.testing.assert_array_equal(called, audio)


def test_tempo_change_and_reset(plugin):
    assert plugin.get_host_bpm() is None
    plugin.set_host_bpm(60)
    render(plugin, reset=False)
    plugin.set_host_bpm(180)
    second = contexts(render(plugin, size=511, reset=False, call=True), 511)
    assert (second.samples[0], second.ppq[0]) == (12000, 0.25)
    third = contexts(render(plugin, reset=False))
    assert (third.samples[0], third.ppq[0]) == (24000, 1)
    for reset in (True, False):
        if not reset:
            plugin.reset()
        c = contexts(render(plugin, reset=reset))
        check_context(c, 180, 48000)
        assert c.samples[0] == c.ppq[0] == 0
    c = contexts(render(plugin, rate=44100, reset=False))
    assert c.samples[0] == c.ppq[0] == 0
    plugin.set_host_bpm(None)
    assert plugin.get_host_bpm() is None
    check_context(contexts(render(plugin, reset=False)), None, 48000)
    plugin.set_host_bpm(60)
    c = contexts(render(plugin, reset=False))
    assert c.samples[0] == c.ppq[0] == 0


def test_bar_boundary(plugin):
    # At 98 BPM exactly 108000 samples make up one 4/4 bar.
    plugin.set_host_bpm(98)
    c = contexts(render(plugin, rate=44100, size=500, duration=2.5), 500)
    assert c.bar[c.samples == 108000].item() == 4
    # Probe individual samples on both sides, including a tempo change at beat 2.
    for offset in (-1, 0, 1):
        plugin.set_host_bpm(196)
        render(plugin, rate=44100, duration=27000 / 44100)
        plugin.set_host_bpm(98)
        duration = (54000 + offset + 0.25) / 44100
        render(plugin, rate=44100, duration=duration, reset=False)
        c = contexts(render(plugin, rate=44100, reset=False))
        assert c.samples[0] == 81000 + offset
        assert c.bar[0] == (0 if offset < 0 else 4)
        assert np.sign(c.ppq[0] - 4) == offset


def test_instance_tempo_and_parameter_collision(timing_plugin):
    params = {"host_bpm": 0.75}
    a = VST3Plugin(timing_plugin, plugin_name="ClockEffect", parameter_values=params)
    b = VST3Plugin(timing_plugin, plugin_name="ClockEffect")
    parameter = "host_bpm"
    assert getattr(a, parameter).raw_value == 0.75
    assert a.get_host_bpm() is None
    a.set_host_bpm(90.5)
    b.set_host_bpm(200)
    setattr(a, parameter, 0.5)
    assert getattr(a, parameter).raw_value == 0.5
    assert a.get_host_bpm() == 90.5
    assert render(a)[0, 0] == 90.5
    assert render(b)[0, 0] == 200
    assert Pedalboard([a])(np.zeros((2, 512), np.float32), 48000)[0, 0] == 90.5


def test_nested_reset(timing_plugin):
    effect = VST3Plugin(timing_plugin, plugin_name="ClockEffect")
    effect.set_host_bpm(90)
    board = Pedalboard([Pedalboard([effect])])
    audio = np.zeros((2, 512), np.float32)
    for expected in (0, 512):
        c = contexts(board(audio, 48000, buffer_size=256, reset=False))
        assert (c.bpm[0], c.samples[0]) == (90, expected)
    board.reset()
    assert contexts(render(effect, reset=False)).samples[0] == 0
    effect.set_host_bpm(None)
    effect.set_host_bpm(90)
    assert contexts(render(effect, reset=False)).samples[0] == 0


def test_shared_child_reset(timing_plugin):
    effect = VST3Plugin(timing_plugin, plugin_name="ClockEffect")
    effect.set_host_bpm(60)
    render(effect)
    board = Pedalboard([effect, effect])
    board.reset()
    assert contexts(render(effect, reset=False)).samples[0] == 0
    with pytest.raises(RuntimeError, match="same plugin"):
        board(np.zeros((2, 512), np.float32), 48000)


def test_invalid_tempo(plugin):
    plugin.set_host_bpm(0.001)
    for value in [0, -1, float("nan"), float("inf"), -float("inf")]:
        with pytest.raises(ValueError, match="host_bpm"):
            plugin.set_host_bpm(value)
    for value in [True, False, "120", [], 1j]:
        with pytest.raises(TypeError, match="host_bpm"):
            plugin.set_host_bpm(value)
    with pytest.raises(OverflowError):
        plugin.set_host_bpm(10**500)
    assert plugin.get_host_bpm() == 0.001
    plugin.set_host_bpm(1200)
    assert plugin.get_host_bpm() == 1200


def test_unrepresentable_position(plugin):
    plugin.set_host_bpm(sys.float_info.max)
    with pytest.raises(OverflowError, match="PPQ"):
        render(plugin, rate=8000, duration=62, size=8000)
    plugin.set_host_bpm(120)
    check_context(contexts(render(plugin)), 120, 48000)


@pytest.mark.parametrize("name", ["ClockEffect", "ClockInstrument"])
def test_concurrent_tempo_and_reset(timing_plugin, name):
    # A hung native reset would also prevent ThreadPoolExecutor from exiting.
    command = [sys.executable, __file__, timing_plugin, name]
    subprocess.run(command, check=True, timeout=30)


def check_concurrent_render(plugin):
    # A reset or setter on the main thread must not split a render into two clocks.
    start = Barrier(2, timeout=10)

    def worker():
        start.wait()
        return contexts(render(plugin, size=64, duration=1, reset=False), 64)

    with ThreadPoolExecutor(1) as pool:
        for bpm in (60, 180, None, 120) * 10:
            plugin.reset()
            old = plugin.get_host_bpm()
            result = pool.submit(worker)
            start.wait()
            plugin.set_host_bpm(bpm)
            plugin.reset()
            c = result.result(timeout=10)
            observed = c.bpm[0] if int(c.flags[0]) & PLAYING else None
            assert observed in (old, bpm)
            check_context(c, observed, 48000)
            if observed is not None:
                np.testing.assert_array_equal(c.samples, np.arange(0, 48000, 64))
            check_context(contexts(render(plugin)), bpm, 48000)


if __name__ == "__main__":
    probe = VST3Plugin(sys.argv[1], plugin_name=sys.argv[2], initialization_timeout=0)
    check_concurrent_render(probe)
