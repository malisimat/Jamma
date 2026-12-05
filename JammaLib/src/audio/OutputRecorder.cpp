#include "OutputRecorder.h"
#include <algorithm>
#include <chrono>
#include <cstring>

using namespace audio;

OutputRecorder::Session::Session(io::FloatWaveFormat format, std::size_t capacity)
	: Format(format), Capacity(capacity), Samples(capacity * format.Channels, 0.0f)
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

void OutputRecorder::Session::Copy(const float* output, std::size_t frames) noexcept
{
	const auto produced = Produced.load(std::memory_order_relaxed);
	const auto consumed = Consumed.load(std::memory_order_acquire);
	if (frames > Capacity - (produced - consumed))
	{
		// Publish failure while the admitted copy is still in flight, including
		// when Stop has already set Closing.
		Gate.fetch_or(Closing | Overflow, std::memory_order_relaxed);
		return;
	}

	const auto at = static_cast<std::size_t>(produced % Capacity);
	const auto first = (std::min)(frames, Capacity - at);
	std::memcpy(Samples.data() + at * Format.Channels, output, first * Format.Channels * sizeof(float));
	if (first < frames)
		std::memcpy(Samples.data(), output + first * Format.Channels,
			(frames - first) * Format.Channels * sizeof(float));
	Produced.store(produced + frames, std::memory_order_release);
}

bool OutputRecorder::Session::WriteAvailable(io::OutputRecordingSink& sink)
{
	const auto consumed = Consumed.load(std::memory_order_relaxed);
	const auto produced = Produced.load(std::memory_order_acquire);
	const auto at = static_cast<std::size_t>(consumed % Capacity);
	const auto frames = (std::min)({static_cast<std::size_t>(produced - consumed), Capacity - at, std::size_t{4096}});
	if (!frames) return true;
	if (!sink.Write(std::span(Samples.data() + at * Format.Channels, frames * Format.Channels))) return false;
	Consumed.store(consumed + frames, std::memory_order_release);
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
				const bool overflow = (Gate.load(std::memory_order_relaxed) & Overflow) != 0;
				const bool armed = Armed.load(std::memory_order_acquire);
				Result = sink->Close(armed, overflow, {});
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

void OutputRecorder::Start(io::FloatWaveFormat format, unsigned int blockFrames, MakeSink makeSink)
{
	if (_state != State::Idle) return;
	_result = {};
	const auto capacity = (std::max)(static_cast<std::uint64_t>(format.SampleRate) / 2,
		static_cast<std::uint64_t>(blockFrames));
	constexpr std::uint64_t maxBytes = 64ull * 1024 * 1024;
	if (!format.IsValid() || !blockFrames || capacity > maxBytes / sizeof(float) / format.Channels)
	{
		_result.Error = "Unsupported recording stream format";
		return;
	}
	try
	{
		_session = std::make_shared<Session>(format, static_cast<std::size_t>(capacity));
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

void OutputRecorder::Capture(const float* output, unsigned int frames) noexcept
{
	if (!_tap.has_value()) return;
	auto session = _tap.borrow();
	// This publisher has exactly one bounded reader. A failed read requires
	// publication churn, so no stable recording can lose a block here.
	if (!session.ReadSucceeded() || !session || !output || !frames) return;
	if (!session->TryEnter()) return;
	session->Copy(output, frames);
	session->Leave();
}
