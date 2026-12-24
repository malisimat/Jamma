#include "OutputRecorder.h"
#include <algorithm>
#include <chrono>
#include <cstring>

using namespace audio;

OutputRecorder::Session::Session(io::FloatWaveFormat format, std::size_t capacity, OutputRecordingInputs inputs)
	: Format(format), Capacity(capacity), Mode(inputs.Mode), OutputStride(inputs.DeviceOutputChannels),
	InputChannels(inputs.Channels),
	OutputDelayFrames(static_cast<std::size_t>(inputs.OutputDelayFrames)),
	Samples(capacity * format.Channels, 0.0f), InputSamples(capacity * InputChannels, 0.0f),
	DelayedOutput(OutputDelayFrames * format.Channels, 0.0f)
{}

bool OutputRecorder::Session::TryEnter() noexcept
{
	unsigned int expected = 0;
	// There is one producer. The only competing transition closes this gate.
	return Gate.compare_exchange_strong(expected, Entered, std::memory_order_acquire,
		std::memory_order_relaxed);
}

void OutputRecorder::Session::Leave() noexcept
{
	Gate.fetch_sub(Entered, std::memory_order_release);
}

void OutputRecorder::Session::Close() noexcept
{
	Gate.fetch_or(Closing, std::memory_order_acq_rel);
}

bool OutputRecorder::Session::Closed() const noexcept
{
	return (Gate.load(std::memory_order_acquire) & Closing) != 0;
}

bool OutputRecorder::Session::Drained() const noexcept
{
	return (Gate.load(std::memory_order_acquire) & (Entered | Closing)) == Closing;
}

void OutputRecorder::Session::Copy(const float* output, std::size_t frames, const float* input,
	unsigned int outputStride, const float* monitorLeft, const float* monitorRight) noexcept
{
	if (outputStride && outputStride != OutputStride)
	{
		Gate.fetch_or(Closing | Incomplete | OutputGeometryChanged, std::memory_order_relaxed);
		return;
	}
	const auto produced = Produced.load(std::memory_order_relaxed);
	const auto consumed = Consumed.load(std::memory_order_acquire);
	if (frames > Capacity - (produced - consumed))
	{
		// Publish failure while the admitted copy is still in flight, including
		// when Stop has already set Closing.
		Gate.fetch_or(Closing | Incomplete, std::memory_order_relaxed);
		return;
	}

	const auto at = static_cast<std::size_t>(produced % Capacity);
	const auto first = (std::min)(frames, Capacity - at);
	if (Mode == OutputRecordingMode::StereoPerformance)
	{
		CopyStereo(output, OutputStride, monitorLeft, monitorRight, at, first, frames);
	}
	else
	{
		CopyFrames(Samples, output, Format.Channels, at, first, frames);
		if (InputChannels) CopyFrames(InputSamples, input, InputChannels, at, first, frames);
	}
	Produced.store(produced + frames, std::memory_order_release);
}

void OutputRecorder::Session::CopyFrames(std::vector<float>& buffer, const float* source,
	unsigned int channels, std::size_t at, std::size_t first, std::size_t frames) noexcept
{
	const auto frontSamples = first * channels;
	const auto backSamples = (frames - first) * channels;
	if (source)
	{
		std::memcpy(buffer.data() + at * channels, source, frontSamples * sizeof(float));
		if (backSamples) std::memcpy(buffer.data(), source + frontSamples, backSamples * sizeof(float));
	}
	else
	{
		std::fill_n(buffer.data() + at * channels, frontSamples, 0.0f);
		if (backSamples) std::fill_n(buffer.data(), backSamples, 0.0f);
	}
}

void OutputRecorder::Session::CopyStereo(const float* output, unsigned int outputStride,
	const float* left, const float* right, std::size_t at, std::size_t first, std::size_t frames) noexcept
{
	if (outputStride == 2u) CopyFrames(Samples, output, 2u, at, first, frames);
	if (!left && !right) CopyFrames(InputSamples, nullptr, 2u, at, first, frames);

	const auto copyChunk = [&](std::size_t destinationFrame, std::size_t frame, std::size_t end) {
		auto* playback = Samples.data() + destinationFrame * 2u;
		auto* monitor = InputSamples.data() + destinationFrame * 2u;
		if (outputStride != 2u)
		{
			const auto* source = output + frame * outputStride;
			for (auto i = frame; i < end; ++i, source += outputStride, playback += 2u)
			{
				playback[0] = source[0];
				playback[1] = source[1];
			}
		}
		if (left || right)
		{
			for (auto i = frame; i < end; ++i, monitor += 2u)
			{
				monitor[0] = left ? left[i] : 0.0f;
				monitor[1] = right ? right[i] : 0.0f;
			}
		}
	};
	copyChunk(at, 0, first);
	if (first < frames) copyChunk(0, first, frames);
}

void OutputRecorder::Session::MixInputs(std::size_t at, std::size_t frames, std::uint64_t consumed) noexcept
{
	// The writer owns these occupied cells until it release-publishes Consumed.
	// ADC arrives from the past and DAC is queued for future playback, so delay
	// the DAC copy by their round trip on the capture timeline.
	auto delayFrame = OutputDelayFrames ? static_cast<std::size_t>(consumed % OutputDelayFrames) : 0;
	for (auto frame = at; frame < at + frames; ++frame)
	{
		auto* output = Samples.data() + frame * Format.Channels;
		if (OutputDelayFrames)
		{
			auto delayed = DelayedOutput.data() + delayFrame * Format.Channels;
			std::swap_ranges(output, output + Format.Channels, delayed);
			if (++delayFrame == OutputDelayFrames) delayFrame = 0;
		}
		const auto* input = InputSamples.data() + frame * InputChannels;
		// Stereo input is already routed to DAC 1/2. In the all-device mode,
		// preserve numbered channels and fold any excess raw inputs.
		for (unsigned int channel = 0; channel < InputChannels; ++channel)
			output[channel % Format.Channels] += input[channel];
	}
}

bool OutputRecorder::Session::WriteAvailable(io::OutputRecordingSink& sink)
{
	const auto consumed = Consumed.load(std::memory_order_relaxed);
	const auto produced = Produced.load(std::memory_order_acquire);
	const auto at = static_cast<std::size_t>(consumed % Capacity);
	const auto frames = (std::min)({static_cast<std::size_t>(produced - consumed), Capacity - at, WriterBatchFrames});
	if (!frames) return true;
	if (InputChannels) MixInputs(at, frames, consumed);
	if (!sink.Write(std::span(Samples.data() + at * Format.Channels, frames * Format.Channels))) return false;
	Consumed.store(consumed + frames, std::memory_order_release);
	return true;
}

bool OutputRecorder::Session::WriteOutputTail(io::OutputRecordingSink& sink)
{
	const auto consumed = Consumed.load(std::memory_order_relaxed);
	auto remaining = consumed ? OutputDelayFrames : 0;
	// If the whole recording was shorter than the delay, the unwritten
	// zero-filled cells precede the saved output on the same timeline.
	auto at = remaining ? static_cast<std::size_t>(consumed % OutputDelayFrames) : 0;
	while (remaining)
	{
		const auto frames = (std::min)({remaining, OutputDelayFrames - at, WriterBatchFrames});
		if (!sink.Write(std::span(DelayedOutput.data() + at * Format.Channels, frames * Format.Channels)))
			return false;
		remaining -= frames;
		at += frames;
		if (at == OutputDelayFrames) at = 0;
	}
	return true;
}

void OutputRecorder::Session::Run(MakeSink makeSink) noexcept
{
	try
	{
		auto sink = makeSink();
		Result = sink->Open(Format);
		if (Result.Error.empty())
		{
			// Cancellation during open leaves the session unarmed. Ready is
			// a handoff to the serialized control owner, which alone publishes.
			Ready.store(true, std::memory_order_release);
			for (;;)
			{
				const bool drained = Drained();
				if (Consumed.load(std::memory_order_relaxed) == Produced.load(std::memory_order_acquire))
				{
					if (drained) break;
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
				else if (!WriteAvailable(*sink))
				{
					Close();
					Result = sink->Close(false, false, "Cannot write recording samples");
					if (Result.Error.empty()) Result.Error = "Cannot write recording samples";
					break;
				}
			}
			if (Result.Error.empty())
			{
				const auto gate = Gate.load(std::memory_order_relaxed);
				const bool incomplete = (gate & Incomplete) != 0;
				const bool armed = Armed.load(std::memory_order_acquire);
				const bool tailWritten = WriteOutputTail(*sink);
				std::string error;
				if (!tailWritten) error = "Cannot write recording output tail";
				else if (gate & OutputGeometryChanged) error = "Recording incomplete: device output channels changed";
				Result = sink->Close(armed && tailWritten, incomplete, std::move(error));
				if (!armed && Result.Error.empty()) Result.Error = "Recording start cancelled";
			}
		}
	}
	catch (const std::exception&)
	{
		Close();
		Result.Error = "Recording writer failed";
	}
	Done.store(true, std::memory_order_release);
}

OutputRecorder::~OutputRecorder()
{
	Join();
}

bool OutputRecorder::CanBuffer(unsigned int sampleRate, unsigned int blockFrames, unsigned int outputChannels,
	unsigned int inputChannels, std::uint64_t delayFrames) noexcept
{
	if (!outputChannels || !sampleRate || !blockFrames) return false;
	constexpr std::uint64_t maxSamples = 64ull * 1024 * 1024 / sizeof(float);
	const auto capacity = (std::max)(static_cast<std::uint64_t>(sampleRate) / 2, static_cast<std::uint64_t>(blockFrames));
	const auto bufferedChannels = static_cast<std::uint64_t>(outputChannels) + inputChannels;
	const auto delay = inputChannels ? delayFrames : 0u;
	return capacity <= maxSamples / bufferedChannels &&
		delay <= (maxSamples - capacity * bufferedChannels) / outputChannels;
}

void OutputRecorder::Start(io::FloatWaveFormat format, unsigned int blockFrames, MakeSink makeSink,
	OutputRecordingInputs inputs)
{
	if (_state != State::Idle) return;
	_result = {};
	const auto capacity = (std::max)(static_cast<std::uint64_t>(format.SampleRate) / 2,
		static_cast<std::uint64_t>(blockFrames));
	const bool stereo = inputs.Mode == OutputRecordingMode::StereoPerformance;
	if (stereo) inputs.Channels = 2u;
	if (!inputs.DeviceOutputChannels) inputs.DeviceOutputChannels = format.Channels;
	const bool validOutput = stereo ? format.Channels == 2u && inputs.DeviceOutputChannels >= 2u
		: inputs.DeviceOutputChannels == format.Channels;
	if (!inputs.Channels) inputs.OutputDelayFrames = 0;
	if (!format.IsValid() || !validOutput ||
		!CanBuffer(format.SampleRate, blockFrames, format.Channels, inputs.Channels, inputs.OutputDelayFrames))
	{
		_result.Error = "Unsupported recording stream format";
		return;
	}
	try
	{
		_session = std::make_shared<Session>(format, static_cast<std::size_t>(capacity), inputs);
		_worker = std::thread([session = _session, makeSink = std::move(makeSink)]() mutable {
			session->Run(std::move(makeSink));
		});
		_state = State::Starting;
	}
	catch (const std::exception&)
	{
		_session.reset();
		_result.Error = "Cannot prepare recording buffer or writer";
	}
}

void OutputRecorder::Stop()
{
	if (!_session || _state == State::Finishing) return;
	_session->Close();
	if (_state == State::Recording) _tap.store({});
	_state = State::Finishing;
}

void OutputRecorder::Pump()
{
	_tap.collect();
	if (!_session) return;
	if (_session->Done.load(std::memory_order_acquire))
	{
		Stop();
		_worker.join();
		_result = std::move(_session->Result);
		_session.reset();
		_state = State::Idle;
	}
	else if (_session->Closed())
		Stop();
	else if (_state == State::Starting && _session->Ready.load(std::memory_order_acquire))
	{
		_session->Armed.store(true, std::memory_order_release);
		_tap.store(_session);
		_state = State::Recording;
	}
}

void OutputRecorder::Join()
{
	Stop();
	if (_worker.joinable())
	{
		_worker.join();
		_result = std::move(_session->Result);
		_session.reset();
	}
	_tap.collect();
	_state = State::Idle;
}

void OutputRecorder::Capture(const float* output, unsigned int frames, const float* input,
	unsigned int outputStride, const float* monitorLeft, const float* monitorRight) noexcept
{
	if (!_tap.has_value()) return;
	auto session = _tap.borrow();
	// This publisher has exactly one bounded reader. A failed read requires
	// publication churn, so no stable recording can lose a block here.
	if (!session.ReadSucceeded() || !session || !output || !frames) return;
	if (!session->TryEnter()) return;
	session->Copy(output, frames, input, outputStride, monitorLeft, monitorRight);
	session->Leave();
}
