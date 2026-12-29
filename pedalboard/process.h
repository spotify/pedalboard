/*
 * pedalboard
 * Copyright 2021 Spotify AB
 *
 * Licensed under the GNU Public License, Version 3.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    https://www.gnu.org/licenses/gpl-3.0.html
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once
#include "JuceHeader.h"

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>

#include "BufferUtils.h"
#include "Plugin.h"
#include "PluginContainer.h"

namespace py = pybind11;

namespace Pedalboard {

inline int process(juce::AudioBuffer<float> &ioBuffer,
                   juce::dsp::ProcessSpec spec,
                   const std::vector<std::shared_ptr<Plugin>> &plugins,
                   bool isProbablyLastProcessCall) {
  int totalOutputLatencySamples = 0;
  int expectedOutputLatency = 0;

  for (auto plugin : plugins) {
    if (!plugin)
      continue;
    expectedOutputLatency += plugin->getLatencyHint();
  }

  int intendedOutputBufferSize = ioBuffer.getNumSamples();

  if (expectedOutputLatency > 0 && isProbablyLastProcessCall) {
    // This is a hint - it's possible that the plugin(s) latency values
    // will change and we'll have to reallocate again later on.
    ioBuffer.setSize(ioBuffer.getNumChannels(),
                     ioBuffer.getNumSamples() + expectedOutputLatency,
                     /* keepExistingContent= */ true,
                     /* clearExtraSpace= */ true);
  }

  // Actually run the plugins over the ioBuffer, in small chunks, to minimize
  // memory usage:
  int startOfOutputInBuffer = 0;
  int lastSampleInBuffer = 0;

  for (auto plugin : plugins) {
    if (!plugin)
      continue;

    int pluginSamplesReceived = 0;

    unsigned int blockSize = spec.maximumBlockSize;
    for (unsigned int blockStart = startOfOutputInBuffer;
         blockStart < (unsigned int)intendedOutputBufferSize;
         blockStart += blockSize) {
      unsigned int blockEnd =
          std::min(blockStart + spec.maximumBlockSize,
                   static_cast<unsigned int>(intendedOutputBufferSize));
      blockSize = blockEnd - blockStart;

      auto ioBlock = juce::dsp::AudioBlock<float>(
          ioBuffer.getArrayOfWritePointers(), ioBuffer.getNumChannels(),
          blockStart, blockSize);
      juce::dsp::ProcessContextReplacing<float> context(ioBlock);

      int outputSamples = plugin->process(context);
      if (outputSamples < 0) {
        throw std::runtime_error(
            "A plugin returned a negative number of output samples! "
            "This is an internal Pedalboard error and should be reported.");
      }
      pluginSamplesReceived += outputSamples;

      int missingSamples = blockSize - outputSamples;
      if (missingSamples < 0) {
        throw std::runtime_error(
            "A plugin returned more samples than were asked for! "
            "This is an internal Pedalboard error and should be reported.");
      }

      if (missingSamples > 0 && pluginSamplesReceived > 0) {
        // This can only happen if the plugin we're using is returning us more
        // than one chunk of audio that's not completely full, which can
        // happen sometimes. In this case, we would end up with gaps in the
        // audio output:
        //               empty  empty  full   part
        //              [______|______|AAAAAA|__BBBB]
        //   end of most recently rendered block-->-^
        // We need to consolidate those gaps by moving them forward in time.
        // To do so, we take the section from the earliest known output to the
        // start of this block, and right-align it to the left side of the
        // current block's content:
        //               empty  empty  part   full
        //              [______|______|__AAAA|AABBBB]
        //   end of most recently rendered block-->-^
        for (int c = 0; c < ioBuffer.getNumChannels(); c++) {
          // Only move the samples received before this latest block was
          // rendered, as audio is right-aligned within blocks by convention.
          int samplesToMove = pluginSamplesReceived - outputSamples;
          float *outputStart =
              ioBuffer.getWritePointer(c) + totalOutputLatencySamples;
          float *expectedOutputEnd =
              ioBuffer.getWritePointer(c) + blockEnd - outputSamples;
          float *expectedOutputStart = expectedOutputEnd - samplesToMove;

          std::memmove((char *)expectedOutputStart, (char *)outputStart,
                       sizeof(float) * samplesToMove);
        }
      }

      lastSampleInBuffer =
          std::max(lastSampleInBuffer, (int)(blockStart + outputSamples));
      startOfOutputInBuffer += missingSamples;
      totalOutputLatencySamples += missingSamples;

      if (missingSamples && isProbablyLastProcessCall) {
        // Resize the IO buffer to give us a bit more room
        // on the end, so we can continue to write delayed output.
        // Only do this if we think this is the last time process is called.
        intendedOutputBufferSize += missingSamples;

        // If we need to reallocate, then we reallocate.
        if (intendedOutputBufferSize > ioBuffer.getNumSamples()) {
          ioBuffer.setSize(ioBuffer.getNumChannels(), intendedOutputBufferSize,
                           /* keepExistingContent= */ true,
                           /* clearExtraSpace= */ true);
        }
      }
    }
  }

  // Trim the output buffer down to size; this operation should be
  // allocation-free.
  jassert(intendedOutputBufferSize <= ioBuffer.getNumSamples());
  ioBuffer.setSize(ioBuffer.getNumChannels(), intendedOutputBufferSize,
                   /* keepExistingContent= */ true,
                   /* clearExtraSpace= */ true,
                   /* avoidReallocating= */ true);
  return intendedOutputBufferSize - totalOutputLatencySamples;
}

// AudioStream also calls Plugin::process, including through nested chains.
// Only the duration of an offline audio render opts into host timing.
inline thread_local bool renderingOfflineAudio = false;

// Collect and lock the graph while Python still holds the GIL, so container
// edits cannot invalidate the snapshot. Always lock in pointer order.
class LockedPlugins {
  // Members are destroyed in reverse order. Keep each plugin alive until
  // after its mutex has been unlocked.
  std::vector<std::shared_ptr<Plugin>> allPlugins;
  std::vector<std::unique_lock<std::mutex>> pluginLocks;

public:
  explicit LockedPlugins(const std::vector<std::shared_ptr<Plugin>> &plugins,
                         bool allowDuplicates = false) {
    for (auto plugin : plugins) {
      if (!plugin)
        continue;
      allPlugins.push_back(plugin);
      if (auto pluginContainer =
              dynamic_cast<PluginContainer *>(plugin.get())) {
        auto children = pluginContainer->getAllPlugins();
        allPlugins.insert(allPlugins.end(), children.begin(), children.end());
      }
    }

    std::sort(allPlugins.begin(), allPlugins.end());
    // A reset can visit the same child twice, but must lock it only once.
    auto end = std::unique(allPlugins.begin(), allPlugins.end());
    if (!allowDuplicates && end != allPlugins.end()) {
      throw std::runtime_error(
          "The same plugin instance is being used multiple times in the same "
          "chain of plugins, which would cause undefined results. Please "
          "ensure that no duplicate plugins are present before calling.");
    }

    pluginLocks.reserve(allPlugins.size());
    for (auto it = allPlugins.begin(); it != end; ++it)
      pluginLocks.emplace_back((*it)->mutex);
  }
};

/**
 * Process a given audio buffer through a list of
 * Pedalboard plugins at a given sample rate.
 * Only supports float processing, not double, at the moment.
 */
py::array_t<float>
processFloat32(const py::array_t<float, py::array::c_style> inputArray,
               double sampleRate, std::vector<std::shared_ptr<Plugin>> plugins,
               unsigned int bufferSize, bool reset) {

  ChannelLayout inputChannelLayout;
  if (!plugins.empty()) {
    std::scoped_lock lock(plugins[0]->mutex);
    inputChannelLayout = plugins[0]->parseAndCacheChannelLayout(inputArray);
  } else {
    inputChannelLayout = detectChannelLayout(inputArray);
  }

  juce::AudioBuffer<float> ioBuffer =
      copyPyArrayIntoJuceBuffer(inputArray, {inputChannelLayout});

  if (ioBuffer.getNumChannels() == 0) {
    unsigned int numChannels = 0;
    unsigned int numSamples = ioBuffer.getNumSamples();
    // We have no channels to process; just return an empty output array with
    // the same shape. Passing zero channels into JUCE breaks some assumptions
    // all over the place.
    py::array_t<float> outputArray;
    if (inputArray.request().ndim == 2) {
      switch (inputChannelLayout) {
      case ChannelLayout::Interleaved:
        outputArray = py::array_t<float>({numSamples, numChannels});
        break;
      case ChannelLayout::NotInterleaved:
        outputArray = py::array_t<float>({numChannels, numSamples});
        break;
      default:
        throw std::runtime_error(
            "Internal error: got unexpected channel layout.");
      }
    } else {
      outputArray = py::array_t<float>(0);
    }
    return outputArray;
  }

  int totalOutputLatencySamples;

  {
    // Unlock before reacquiring the GIL, including on exceptions.
    std::optional<py::gil_scoped_release> release;
    LockedPlugins locked(plugins);
    release.emplace();

    bufferSize = std::min(bufferSize, (unsigned int)ioBuffer.getNumSamples());

    if (reset) {
      for (auto plugin : plugins) {
        if (!plugin)
          continue;
        plugin->reset();
      }
    }

    juce::dsp::ProcessSpec spec;
    spec.sampleRate = sampleRate;
    spec.maximumBlockSize = static_cast<juce::uint32>(bufferSize);
    spec.numChannels = static_cast<juce::uint32>(ioBuffer.getNumChannels());

    for (auto plugin : plugins) {
      if (!plugin)
        continue;
      plugin->prepare(spec);
    }

    // Actually run the process method of all plugins.
    juce::ScopedValueSetter<bool> offline(renderingOfflineAudio, true);
    int samplesReturned = process(ioBuffer, spec, plugins, reset);
    totalOutputLatencySamples = ioBuffer.getNumSamples() - samplesReturned;
  }

  return copyJuceBufferIntoPyArray(ioBuffer, inputChannelLayout,
                                   totalOutputLatencySamples,
                                   inputArray.request().ndim);
}

py::array_t<float> process(py::array inputArray, double sampleRate,
                           const std::vector<std::shared_ptr<Plugin>> plugins,
                           unsigned int bufferSize, bool reset) {
  py::array_t<float, py::array::c_style> float32InputArray;
  switch (inputArray.dtype().char_()) {
  case 'f':
    float32InputArray = inputArray;
    break;
  case 'd':
    float32InputArray = inputArray.attr("astype")("float32");
    break;
  default:
    throw py::type_error("Pedalboard only supports 32-bit and 64-bit floating "
                         "point audio for processing.");
  }

  return processFloat32(float32InputArray, sampleRate, plugins, bufferSize,
                        reset);
}

} // namespace Pedalboard