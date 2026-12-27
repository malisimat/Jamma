#include "AsioStream.h"
#include "rtaudio/include/asio.h"
#include <utility>

namespace audio
{
	AsioStream::AsioStream() : RtAudio(RtAudio::WINDOWS_ASIO)
	{
		// Both instances are unopened. Construct before replacing so allocation or
		// COM setup failure leaves base-class destruction with a valid backend.
		auto backend = std::make_unique<Backend>();
		delete std::exchange(rtapi_, backend.release());
	}

	AsioStream::AsioStream(std::unique_ptr<Backend> backend) : RtAudio(RtAudio::WINDOWS_ASIO)
	{
		delete std::exchange(rtapi_, backend.release());
	}

	long AsioStream::Backend::StopDriver() { return ASIOStop(); }

	long AsioStream::Backend::QueryDriverLatencies(long* input, long* output)
	{
		return ASIOGetLatencies(input, output);
	}

	AsioLatencyReport AsioStream::Backend::QueryLatenciesFromOwner() noexcept
	{
		AsioLatencyReport report;
		if (std::this_thread::get_id() != _owner || !isStreamOpen()) return report;
		report.Queried = true;
		report.Status = _queryDriverLatencies(&report.RawInputSamples, &report.RawOutputSamples);
		if (report.Status == ASE_OK)
		{
			if (report.RawInputSamples >= 0)
				report.InputSamples = static_cast<unsigned int>(report.RawInputSamples);
			if (report.RawOutputSamples >= 0)
				report.OutputSamples = static_cast<unsigned int>(report.RawOutputSamples);
		}
		return report;
	}

	void AsioStream::Backend::StartFromOwner()
	{
		if (std::this_thread::get_id() != _owner)
		{
			_resetRequested.store(true, std::memory_order_release);
			return;
		}
		FinishPreparationFromOwner();
		startStream();
	}

	void AsioStream::Backend::FinishPreparationFromOwner() noexcept
	{
		if (std::this_thread::get_id() != _owner || !_preparing) return;
		// Buffer creation may report the prepared rate. Keep later notifications
		// even if the owner leaves this stream paused before its first start.
		_resetRequested.store(false, std::memory_order_release);
		_preparing = false;
	}

	void AsioStream::Backend::StopFromOwner()
	{
		if (std::this_thread::get_id() != _owner)
		{
			_resetRequested.store(true, std::memory_order_release);
			return;
		}
		if (!IsActive()) return;
		// A vanished device cannot drain more output callbacks. ASIOStop itself
		// is the lifetime barrier; its success, not silence/heartbeat, allows close.
		const auto result = _stopDriver();
		if (result == ASE_OK) { stream_.state = STREAM_STOPPED; return; }
		// Failure leaves the previous active/stopping state untouched: callbacks
		// may still be reading it, and no lifetime barrier has been established.
		const std::string message = "ASIO driver stop failed (" + std::to_string(result) + "); backend retained";
		// RtApi::error automatically aborts on a non-warning: that would recurse
		// into stopStream and could obscure the original failed lifetime barrier.
		const auto callback = reinterpret_cast<RtAudioErrorCallback>(stream_.callbackInfo.errorCallback);
		if (callback) callback(RtAudioError::SYSTEM_ERROR, message);
		else throw RtAudioError(message, RtAudioError::SYSTEM_ERROR);
	}

	void AsioStream::Backend::closeStream()
	{
		if (std::this_thread::get_id() != _owner)
		{
			_resetRequested.store(true, std::memory_order_release);
			return;
		}
		if (IsActive()) StopFromOwner();
		if (IsActive()) return;
		if (!isStreamOpen()) return;
		RtApiAsio::closeStream();
	}
}
