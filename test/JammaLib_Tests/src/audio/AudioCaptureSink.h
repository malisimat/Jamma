#pragma once

#include "base/MultiAudioSink.h"

namespace test
{
    class AudioCaptureSink final : public base::AudioSink
    {
    public:
        explicit AudioCaptureSink(unsigned int bufferSize) : _samples(bufferSize, 0.0f) {}

        void OnBlockWrite(const base::AudioWriteRequest& request, int offset) override
        {
            for (auto frame = 0u; frame < request.numSamps; ++frame)
            {
                const auto destination = _writeIndex + offset + frame;
                if (destination < _samples.size())
                {
                    const auto sample = request.samples[frame * request.stride];
                    _samples[destination] = request.fadeNew * sample + request.fadeCurrent * _samples[destination];
                }
            }
        }

        void EndWrite(unsigned int frames, bool updateIndex) override
        {
            if (updateIndex) _writeIndex += frames;
        }

        bool IsFilled() const { return _writeIndex >= _samples.size(); }
        const std::vector<float>& Samples() const { return _samples; }

    private:
        std::vector<float> _samples;
    };

    class MultiChannelCaptureSink final : public base::MultiAudioSink
    {
    public:
        explicit MultiChannelCaptureSink(unsigned int bufferSize) : MultiChannelCaptureSink(1u, bufferSize) {}

        MultiChannelCaptureSink(unsigned int channels, unsigned int bufferSize)
        {
            _sinks.reserve(channels);
            for (auto channel = 0u; channel < channels; ++channel)
                _sinks.push_back(std::make_shared<AudioCaptureSink>(bufferSize));
        }

        unsigned int NumInputChannels(base::Audible::AudioSourceType) const override
        {
            return static_cast<unsigned int>(_sinks.size());
        }

        bool IsFilled() const { return _sinks.at(0)->IsFilled(); }
        const std::vector<float>& Samples(unsigned int channel = 0u) const { return _sinks.at(channel)->Samples(); }

    protected:
        const std::shared_ptr<base::AudioSink> _InputChannel(unsigned int channel, base::Audible::AudioSourceType) override
        {
            if (channel < _sinks.size()) return _sinks[channel];
            return nullptr;
        }

    private:
        std::vector<std::shared_ptr<AudioCaptureSink>> _sinks;
    };
}
