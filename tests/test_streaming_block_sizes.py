import numpy as np
import pytest

from pedalboard import (
    Chorus,
    Compressor,
    Delay,
    HighpassFilter,
    HighShelfFilter,
    LadderFilter,
    Limiter,
    LowpassFilter,
    LowShelfFilter,
    Pedalboard,
    PeakFilter,
    Phaser,
)

SAMPLE_RATE = 48000

PLUGINS = [
    lambda: LowpassFilter(1000),
    lambda: HighpassFilter(500),
    lambda: LowShelfFilter(200, 6),
    lambda: HighShelfFilter(4000, -6),
    lambda: PeakFilter(1000, 6, 1),
    lambda: LadderFilter(cutoff_hz=800),
    lambda: Delay(0.001, 0.3, 0.5),
    lambda: Compressor(-20, 4),
    lambda: Limiter(),
    lambda: Phaser(),
    lambda: Chorus(),
    lambda: Pedalboard([LowpassFilter(1000), Delay(0.001, 0.3, 0.5)]),
]

# Chunk boundaries for a 3000-sample signal. The cases that grow the chunk
# size after the first call used to reset the plugin's state.
SPLITS = [
    [1000],  # second chunk longer than the first
    [1],  # one-sample first chunk
    [10, 100, 1000],  # chunk size grows on every call
    [2000],  # second chunk shorter than the first
    [500, 1000, 1500, 2000, 2500],  # fixed chunk size
    [7, 8, 9, 2000, 2001],  # irregular, includes one-sample chunks
]


def _process_in_chunks(plugin, signal, boundaries, buffer_size=None):
    kwargs = {} if buffer_size is None else {"buffer_size": buffer_size}
    chunks = np.split(signal, boundaries, axis=1)
    outputs = [plugin(chunk, SAMPLE_RATE, reset=False, **kwargs) for chunk in chunks]
    return np.concatenate(outputs, axis=1)


@pytest.mark.parametrize("boundaries", SPLITS, ids=str)
@pytest.mark.parametrize("make_plugin", PLUGINS)
@pytest.mark.parametrize("num_channels", [1, 2])
def test_chunked_processing_matches_one_call(make_plugin, boundaries, num_channels):
    """
    Processing a signal in chunks with reset=False must give the same output
    as processing it in one call, whatever the chunk sizes. A chunk longer than
    all previous chunks used to re-prepare the plugin and clear its state.
    """
    if boundaries[0] < num_channels:
        pytest.skip("channel layout of a first chunk this short is ambiguous")
    signal = np.random.default_rng(0).uniform(-1, 1, (num_channels, 3000)).astype(np.float32)
    expected = make_plugin()(signal, SAMPLE_RATE)
    actual = _process_in_chunks(make_plugin(), signal, boundaries)
    assert actual.shape == expected.shape
    np.testing.assert_allclose(actual, expected, rtol=0, atol=1e-6)
