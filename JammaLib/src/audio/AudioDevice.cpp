#include "../../../console/DiagnosticThread.h"
#include "AudioDevice.h"
#include "AsioStream.h"
#include "OutputRecorder.h"
#include "ChannelMixer.h"
#include "PlaybackRate.h"
#include "Constants.h"
#include <sstream>
#include <cmath>
#include <limits>
#include <set>

using namespace audio;

void AudioDevice::ReportBackendError(RtAudioError::Type type, const std::string& message) noexcept
{
	console::DiagnosticThread::BackendError(static_cast<int>(type), message);
}

void AudioStreamParams::PrintParams() const
{
	std::cout << "[ASIO] running " << Name << " rate=" << SampleRate
		<< " input=" << NumInputChannels << " output=" << NumOutputChannels
		<< " buffer=" << BufSize << " buffers=" << NumBuffers
		<< " inputLatency=" << InputLatency << " outputLatency=" << OutputLatency << std::endl;
}

AudioDevice::AudioDevice() : _audioStreamParams(), _stream(), _streamState(StreamState::CLOSED) {}

AudioDevice::AudioDevice(AudioStreamParams params, std::unique_ptr<AsioStream> stream) :
	_audioStreamParams(std::move(params)), _stream(std::move(stream)), _streamState(StreamState::CLOSED)
{
	if (_stream)
		_streamState = _stream->isStreamRunning() ? StreamState::RUNNING :
			(_stream->isStreamOpen() ? StreamState::STOPPED : StreamState::CLOSED);
}

AudioDevice::~AudioDevice()
{
	// A failed backend barrier cannot authorize destroying driver resources.
	// AudioHost also quarantines callback userdata on this fatal teardown path.
	if (!TryStop()) (void)_stream.release();
}

bool AudioDevice::IsRunning() const { return _stream && _stream->IsActive(); }
bool AudioDevice::IsOpen() const { return _stream && _stream->isStreamOpen(); }
bool AudioDevice::ResetRequested() const { return _stream && _stream->ResetRequested(); }

void AudioDevice::SetDevice(std::unique_ptr<AsioStream> device)
{
	if (!TryStop()) return;
	_stream = std::move(device);
	_streamState = _stream && _stream->isStreamRunning() ? StreamState::RUNNING :
		(_stream && _stream->isStreamOpen() ? StreamState::STOPPED : StreamState::CLOSED);
}

bool AudioDevice::Start()
{
	if (!_stream) return false;
	try
	{
		if (!_stream->isStreamRunning()) _stream->startStream();
		if (!_stream->isStreamRunning()) return false;
		_streamState = StreamState::RUNNING;
		return true;
	}
	catch (const RtAudioError& err)
	{
		std::cout << "[ASIO] start failed: " << err.getMessage() << std::endl;
		_streamState = _stream->isStreamRunning() ? StreamState::RUNNING : StreamState::STOPPED;
		return false;
	}
}

void AudioDevice::Stop()
{
	(void)TryStop();
}

bool AudioDevice::TryStop()
{
	if (!_stream) return true;
	try
	{
		if (_stream->IsActive()) _stream->stopStream();
		if (_stream->IsActive()) return false;
		if (_stream->isStreamOpen()) _stream->closeStream();
		if (_stream->isStreamOpen()) return false;
	}
	catch (const RtAudioError& err)
	{
		std::cout << "[ASIO] stop failed: " << err.getMessage() << std::endl;
		return false;
	}
	_streamState = StreamState::CLOSED;
	return true;
}

bool AudioDevice::Pause()
{
	if (!_stream || !_stream->IsActive()) return false;
	try
	{
		_stream->stopStream();
		if (_stream->IsActive()) return false;
		_streamState = StreamState::PAUSED;
		return true;
	}
	catch (const RtAudioError& err) { std::cout << "[ASIO] pause failed: " << err.getMessage() << std::endl; return false; }
}

bool AudioDevice::Resume()
{
	if (!_stream || _streamState != StreamState::PAUSED) return false;
	return Start();
}

AudioStreamParams AudioDevice::GetAudioStreamParams() { return _audioStreamParams; }

AudioStreamParams AudioDevice::ObserveLatencies(std::uint64_t settingsRevision)
{
	auto observed = _audioStreamParams;
	observed.LatencyReport = _stream ? _stream->QueryLatencies() : AsioLatencyReport{};
	observed.InputLatency = observed.OutputLatency = 0u;
	observed.InputLatencySource = observed.OutputLatencySource = LatencySource::Inactive;
	observed.LatencyRevision = ++_nextLatencyRevision;
	if (!observed.StreamRevision) observed.StreamRevision = observed.LatencyRevision;
	observed.SettingsRevision = settingsRevision;
	return observed;
}

void AudioDevice::SetResolvedLatencies(const AudioStreamParams& params) noexcept
{
	_audioStreamParams.LatencyReport = params.LatencyReport;
	_audioStreamParams.InputLatency = params.InputLatency;
	_audioStreamParams.OutputLatency = params.OutputLatency;
	_audioStreamParams.InputLatencySource = params.InputLatencySource;
	_audioStreamParams.OutputLatencySource = params.OutputLatencySource;
	_audioStreamParams.StreamRevision = params.StreamRevision;
	_audioStreamParams.SettingsRevision = params.SettingsRevision;
	_audioStreamParams.LatencyRevision = params.LatencyRevision;
}

bool AudioDevice::ValidateLatencyIntent(const io::UserConfig::AudioSettings& settings, std::string& error)
{
	const auto valid = [](std::optional<int> samples)
	{
		return !samples || (*samples >= 0 && static_cast<unsigned int>(*samples) <= constants::MaxLoopBufferSize);
	};
	if (valid(settings.ManualInputLatency) && valid(settings.ManualOutputLatency)) return true;
	error = "Manual audio latency is outside the supported sample range";
	return false;
}

bool AudioDevice::ResolveLatencies(AudioStreamParams& params,
	const io::UserConfig::AudioSettings& settings, std::string& error)
{
	error.clear();
	if (!ValidateLatencyIntent(settings, error)) return false;
	if (params.BufSize == 0u || params.BufSize > constants::MaxBlockSize)
	{
		error = "Negotiated audio buffer exceeds engine block capacity";
		return false;
	}
	const auto resolve = [](unsigned int channels, std::optional<int> manual,
		std::optional<unsigned int> device, unsigned int& samples, LatencySource& source)
	{
		samples = 0u;
		source = LatencySource::Inactive;
		if (!channels) return true;
		if (manual)
		{
			samples = static_cast<unsigned int>(*manual);
			source = LatencySource::Manual;
		}
		else if (device)
		{
			samples = *device;
			source = LatencySource::Device;
		}
		else return false;
		return true;
	};
	const bool input = resolve(params.NumInputChannels, settings.ManualInputLatency, params.LatencyReport.InputSamples,
		params.InputLatency, params.InputLatencySource);
	const bool output = resolve(params.NumOutputChannels, settings.ManualOutputLatency, params.LatencyReport.OutputSamples,
		params.OutputLatency, params.OutputLatencySource);
	if (!input || !output)
	{
		error = !input ? "Input latency is unavailable; enter a Manual input latency"
			: "Output latency is unavailable; enter a Manual output latency";
		return false;
	}

	const auto history = io::UserConfig::TriggerHistorySamples(params.SampleRate);
	if (!history)
	{
		error = "Negotiated sample rate exceeds capture history limits";
		return false;
	}
	const auto alignment = static_cast<std::uint64_t>(*history) + constants::MaxLoopFadeSamps;
	const auto sourceAge = (std::max)(alignment, static_cast<std::uint64_t>(params.InputLatency));
	const auto sourceHistory = static_cast<std::uint64_t>(params.SampleRate) * 2u + constants::MaxLoopFadeSamps;
	const auto mixerFrames = alignment - (std::min)(alignment, static_cast<std::uint64_t>(params.InputLatency)) + params.BufSize;
	const auto dacFrames = (std::max)(ChannelMixer::DefaultBufferSize, params.BufSize);
	const auto rateHistoryFrames = (std::max)(static_cast<std::uint64_t>(params.SampleRate) * 2u,
		alignment + params.InputLatency) + 130u;
	// A positive trigger pre-delay can pin an additional history window at the seam.
	if (sourceAge + *history > sourceHistory || sourceAge + params.OutputLatency > sourceHistory ||
		sourceAge + params.OutputLatency > (std::numeric_limits<std::int32_t>::max)() ||
		!PlaybackRateHistory::CanPrepareCaptureHistory(rateHistoryFrames) ||
		mixerFrames * params.NumInputChannels + static_cast<std::uint64_t>(dacFrames) * params.NumOutputChannels >
			constants::MaxLoopBufferSize)
	{
		error = "Audio latency exceeds supported capture history or mixer capacity";
		return false;
	}
	const auto roundTrip = static_cast<std::uint64_t>(params.InputLatency) + params.OutputLatency;
	const auto exceedsRecorderBudget = [&](unsigned int outputs, unsigned int inputs)
	{
		return OutputRecorder::CanBuffer(params.SampleRate, params.BufSize, outputs, inputs, 0u) &&
			!OutputRecorder::CanBuffer(params.SampleRate, params.BufSize, outputs, inputs, roundTrip);
	};
	if (exceedsRecorderBudget(params.NumOutputChannels, params.NumInputChannels) ||
		(params.NumOutputChannels >= 2u && exceedsRecorderBudget(2u, 2u)))
	{
		error = "Audio round-trip latency exceeds the output recording buffer";
		return false;
	}
	return true;
}

void AudioDevice::LogLatencies(const char* reason, const AudioStreamParams& params,
	const io::UserConfig::AudioSettings& settings, const std::string& error) noexcept
try
{
	const auto sourceName = [](LatencySource source)
	{
		switch (source)
		{
		case LatencySource::Device: return "Device";
		case LatencySource::Manual: return "Manual";
		default: return "Inactive";
		}
	};
	const auto ms = [&](unsigned int samples) { return params.SampleRate ? samples * 1000.0 / params.SampleRate : 0.0; };
	std::ostringstream line;
	line << "[ASIO latency] reason=" << reason << " streamRevision=" << params.StreamRevision
		<< " settingsRevision=" << params.SettingsRevision << " latencyRevision=" << params.LatencyRevision
		<< " device='" << params.Name << "' rate=" << params.SampleRate
		<< " buffer=" << params.BufSize << " buffers=" << params.NumBuffers
		<< " query=" << (params.LatencyReport.Queried ? std::to_string(params.LatencyReport.Status) : "unavailable")
		<< " rawInput=" << params.LatencyReport.RawInputSamples << " rawOutput=" << params.LatencyReport.RawOutputSamples
		<< " inputMode=" << (settings.ManualInputLatency ? "Manual" : "Auto")
		<< " inputSamples=" << params.InputLatency << " inputSource=" << sourceName(params.InputLatencySource)
		<< " inputMs=" << ms(params.InputLatency)
		<< " outputMode=" << (settings.ManualOutputLatency ? "Manual" : "Auto")
		<< " outputSamples=" << params.OutputLatency << " outputSource=" << sourceName(params.OutputLatencySource)
		<< " outputMs=" << ms(params.OutputLatency);
	if (!error.empty()) line << " error='" << error << "'";
	std::cout << line.str() << std::endl;
}
catch (...) {}

void AudioDevice::LogLatencyRejection(const char* reason, const io::UserConfig::AudioSettings& settings,
	std::uint64_t settingsRevision, const std::string& error) noexcept
try
{
	AudioStreamParams attempted{settings.Name, settings.SampleRate, settings.NumBuffers, settings.BufSize,
		0u, 0u, settings.NumChannelsIn, settings.NumChannelsOut};
	attempted.SettingsRevision = settingsRevision;
	LogLatencies(reason, attempted, settings, error);
}
catch (...) {}

AsioInventory AudioDevice::DiscoverAsio()
{
	AsioInventory inventory;
	try
	{
		RtAudio api(RtAudio::WINDOWS_ASIO);
		// Inventory reads every driver to build candidate metadata. RtAudio emits
		// warnings directly for unavailable drivers; keep those quiet here and
		// report failures only when the rig actually selects a device.
		api.showWarnings(false);
		const auto count = api.getDeviceCount();
		try { inventory.DefaultInputId = api.getDefaultInputDevice(); }
		catch (const RtAudioError&) {}
		try { inventory.DefaultOutputId = api.getDefaultOutputDevice(); }
		catch (const RtAudioError&) {}
		for (auto id = 0u; id < count; ++id)
		{
			AsioDeviceInfo device;
			device.Id = id;
			device.DefaultInput = inventory.DefaultInputId == id;
			device.DefaultOutput = inventory.DefaultOutputId == id;
			try
			{
				const auto info = api.getDeviceInfo(id);
				device.Name = info.name;
				device.Probed = info.probed;
				device.InputChannels = info.inputChannels;
				device.OutputChannels = info.outputChannels;
				device.SampleRates = info.sampleRates;
				device.PreferredSampleRate = info.preferredSampleRate;
				if (!info.probed) device.ProbeError = "driver did not probe successfully";
			}
			catch (const RtAudioError& err) { device.ProbeError = err.getMessage(); }
			inventory.Devices.push_back(std::move(device));
		}
	}
	catch (const RtAudioError& err) { inventory.EnumerationError = err.getMessage(); }
	return inventory;
}

std::vector<unsigned int> AudioDevice::OrderedRates(const std::vector<unsigned int>& rates, unsigned int preferred)
{
	auto ordered = rates;
	std::sort(ordered.begin(), ordered.end(), [preferred](unsigned int a, unsigned int b)
	{
		const auto distanceA = a > preferred ? a - preferred : preferred - a;
		const auto distanceB = b > preferred ? b - preferred : preferred - b;
		return distanceA == distanceB ? a < b : distanceA < distanceB;
	});
	ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());
	return ordered;
}

std::vector<unsigned int> AudioDevice::OrderedCandidateIds(const AsioInventory& inventory,
	const io::UserConfig::AudioSettings& settings, bool generatedRig)
{
	std::vector<unsigned int> ids;
	const auto append = [&ids](const AsioDeviceInfo& device)
	{
		if (device.Probed && std::find(ids.begin(), ids.end(), device.Id) == ids.end())
			ids.push_back(device.Id);
	};
	if (!generatedRig && !settings.Name.empty())
		for (const auto& device : inventory.Devices)
			if (device.Name == settings.Name) append(device);
	const auto appendId = [&](const std::optional<unsigned int>& id)
	{
		if (id)
			for (const auto& device : inventory.Devices)
				if (device.Id == *id) append(device);
	};
	if (generatedRig || settings.NumChannelsOut > 0u)
	{
		appendId(inventory.DefaultOutputId);
		appendId(inventory.DefaultInputId);
	}
	else
	{
		appendId(inventory.DefaultInputId);
		appendId(inventory.DefaultOutputId);
	}
	for (const auto& device : inventory.Devices)
		if (device.OutputChannels > 0u && (device.InputChannels > 0u || !generatedRig))
			append(device);
	for (const auto& device : inventory.Devices) append(device);
	if (generatedRig)
	{
		std::stable_partition(ids.begin(), ids.end(), [&inventory](unsigned int id)
		{
			const auto found = std::find_if(inventory.Devices.begin(), inventory.Devices.end(),
				[id](const AsioDeviceInfo& device) { return device.Id == id; });
			return found != inventory.Devices.end() && found->InputChannels >= 2u && found->OutputChannels >= 2u;
		});
	}
	return ids;
}

std::vector<std::pair<unsigned int, unsigned int>> AudioDevice::GeneratedChannelPairs(
	unsigned int inputChannels, unsigned int outputChannels)
{
	std::vector<std::pair<unsigned int, unsigned int>> pairs;
	if (outputChannels == 0u) return pairs;
	const auto add = [&pairs](unsigned int in, unsigned int out)
	{
		const auto pair = std::make_pair(in, out);
		if (std::find(pairs.begin(), pairs.end(), pair) == pairs.end()) pairs.push_back(pair);
	};
	// Descend one direction at a time so a driver accepting 25 of 32 inputs
	// is tested before dropping to a stereo pair. Keep the other direction full.
	for (auto in = inputChannels; in > 1u; --in) add(in, outputChannels);
	for (auto out = outputChannels; out > 1u; --out) add(inputChannels, out);
	// Some drivers require both directions to shrink together.
	for (auto reduction = 1u; reduction < std::min(inputChannels, outputChannels); ++reduction)
		add(inputChannels - reduction, outputChannels - reduction);
	add(std::min(inputChannels, 2u), std::min(outputChannels, 2u));
	add(std::min(inputChannels, 1u), std::min(outputChannels, 2u));
	add(0u, std::min(outputChannels, 2u));
	add(std::min(inputChannels, 2u), 1u);
	add(std::min(inputChannels, 1u), 1u);
	add(0u, 1u);
	return pairs;
}

std::vector<AsioConfiguration> AudioDevice::GeneratedAttemptPlan(
	unsigned int inputChannels, unsigned int outputChannels,
	const std::vector<unsigned int>& rates, bool stereoPass, std::size_t maxAttempts)
{
	std::vector<AsioConfiguration> plan;
	const auto pairs = GeneratedChannelPairs(inputChannels, outputChannels);
	const bool hasStereo = inputChannels >= 2u && outputChannels >= 2u;
	// Reserve one attempt per rate for stereo before the bounded descent can run out.
	const auto stereoReserve = stereoPass && hasStereo ? std::min(maxAttempts, rates.size()) : 0u;
	for (const auto [inputs, outputs] : pairs)
	{
		const bool stereo = inputs >= 2u && outputs >= 2u;
		if (stereo != stereoPass || (stereoPass && inputs == 2u && outputs == 2u)) continue;
		const auto limit = maxAttempts - stereoReserve;
		for (const auto rate : rates)
		{
			if (plan.size() >= limit) break;
			plan.push_back({ inputs, outputs, rate });
		}
		if (plan.size() >= limit) break;
	}
	if (stereoReserve)
		for (const auto rate : rates)
		{
			if (plan.size() >= maxAttempts) break;
			plan.push_back({ 2u, 2u, rate });
		}
	return plan;
}

std::optional<std::unique_ptr<AudioDevice>> AudioDevice::Open(
	std::function<int(void*, void*, unsigned int, double, RtAudioStreamStatus, void*)> onAudio,
	std::function<void(RtAudioError::Type, const std::string&)> onError,
	io::UserConfig::AudioSettings settings, void* audioSink, bool generatedRig,
	const AsioInventory* suppliedInventory, AsioOpenReport* report,
	const std::function<void(const AudioStreamParams&)>& prepareForStart, bool exactSelection,
	std::uint64_t settingsRevision, const char* reason, bool startImmediately)
{
	(void)onError; // The bounded backend mailbox handles callbacks, including asynchronous faults.
	AsioInventory discovered;
	if (!suppliedInventory) { discovered = DiscoverAsio(); suppliedInventory = &discovered; }
	if (report) *report = {};
	std::string validationError;
	if (!ValidateLatencyIntent(settings, validationError))
	{
		LogLatencyRejection(reason, settings, settingsRevision, validationError);
		if (report) { AsioAttempt failed; failed.Name = settings.Name; failed.Error = validationError;
			report->Attempts.push_back(std::move(failed)); }
		return std::nullopt;
	}
	const auto exactId = exactSelection ? ValidateExactSelection(*suppliedInventory, settings, validationError) :
		std::optional<unsigned int>{};
	if (exactSelection && !exactId)
	{
		LogLatencyRejection(reason, settings, settingsRevision, validationError);
		if (report) { AsioAttempt failed; failed.Name = settings.Name; failed.Error = validationError;
			report->Attempts.push_back(std::move(failed)); }
		return std::nullopt;
	}
	const auto candidateIds = exactSelection ? std::vector<unsigned int>{ *exactId } :
		OrderedCandidateIds(*suppliedInventory, settings, generatedRig);

	// Each generated pass has its own per-driver budget. Try stereo on every
	// candidate before accepting degraded capture or playback on any candidate.
	constexpr std::size_t maxAttemptsPerDevice = 2048u;
	for (unsigned int pass = 0u; pass < (generatedRig ? 2u : 1u); ++pass)
	{
	for (const auto candidateId : candidateIds)
	{
		const auto found = std::find_if(suppliedInventory->Devices.begin(), suppliedInventory->Devices.end(),
			[candidateId](const AsioDeviceInfo& device) { return device.Id == candidateId; });
		if (found == suppliedInventory->Devices.end()) continue;
		const auto* candidate = &*found;
		if (candidate->SampleRates.empty() || (generatedRig && candidate->OutputChannels == 0u))
		{
			std::cout << "[ASIO] skip " << candidate->Name << ": no output or supported rate" << std::endl;
			continue;
		}
		const auto rates = OrderedRates(candidate->SampleRates, settings.SampleRate);
		auto plan = generatedRig ? GeneratedAttemptPlan(candidate->InputChannels,
			candidate->OutputChannels, rates, pass == 0u, maxAttemptsPerDevice) :
			std::vector<AsioConfiguration>{};
		if (exactSelection)
			plan.push_back({ settings.NumChannelsIn, settings.NumChannelsOut, settings.SampleRate });
		else if (!generatedRig)
			for (const auto rate : rates)
			{
				if (plan.size() >= maxAttemptsPerDevice) break;
				plan.push_back({ std::min(settings.NumChannelsIn, candidate->InputChannels),
					std::min(settings.NumChannelsOut, candidate->OutputChannels), rate });
			}
		for (const auto& configuration : plan)
		{
			const auto inputs = configuration.InputChannels;
			const auto outputs = configuration.OutputChannels;
			const auto rate = configuration.SampleRate;
			if (inputs == 0u && outputs == 0u) continue;
				AsioAttempt attempt{ candidate->Id, candidate->Name, inputs, outputs,
					rate, settings.BufSize, settings.NumBuffers };
				std::cout << "[ASIO] attempt id=" << attempt.DeviceId << " name=" << attempt.Name
					<< " input=" << inputs << " output=" << outputs << " rate=" << rate
					<< " buffer=" << settings.BufSize << " buffers=" << settings.NumBuffers << std::endl;
				std::unique_ptr<AudioDevice> openedDevice;
				AudioStreamParams params{candidate->Name, rate, settings.NumBuffers, settings.BufSize, 0u, 0u, inputs, outputs};
				params.SettingsRevision = settingsRevision;
				try
				{
					auto stream = std::make_unique<AsioStream>();
					// openStream saves metadata by probing every ASIO driver again.
					// Silence incidental probe warnings; selected-stream failures still
					// reach the open report or the installed backend error callback.
					stream->showWarnings(false);
					if (exactSelection)
					{
						const auto current = stream->getDeviceInfo(candidate->Id);
						if (!current.probed || current.name != candidate->Name ||
							inputs > current.inputChannels || outputs > current.outputChannels ||
							std::find(current.sampleRates.begin(), current.sampleRates.end(), rate) == current.sampleRates.end())
							throw std::runtime_error("Selected ASIO device changed since enumeration");
					}
					RtAudio::StreamParameters inParams;
					inParams.deviceId = candidate->Id;
					inParams.nChannels = inputs;
					inParams.firstChannel = 0u;
					RtAudio::StreamParameters outParams;
					outParams.deviceId = candidate->Id;
					outParams.nChannels = outputs;
					outParams.firstChannel = 0u;
					RtAudio::StreamOptions options;
					options.numberOfBuffers = settings.NumBuffers;
					auto bufferSize = settings.BufSize;
					stream->openStream(outputs ? &outParams : nullptr, inputs ? &inParams : nullptr,
						RTAUDIO_FLOAT32, rate, &bufferSize, *onAudio.target<RtAudioCallback>(),
						audioSink, &options, &AudioDevice::ReportBackendError);
					attempt.Opened = stream->isStreamOpen();
					if (!attempt.Opened) { attempt.Error = "stream did not open"; }
					else
					{
						params.SampleRate = stream->getStreamSampleRate();
						params.NumBuffers = options.numberOfBuffers;
						params.BufSize = bufferSize;
						openedDevice = std::make_unique<AudioDevice>(params, std::move(stream));
						params = openedDevice->ObserveLatencies(settingsRevision);
						if (!ResolveLatencies(params, settings, attempt.Error))
							throw std::runtime_error(attempt.Error);
						if (prepareForStart) prepareForStart(params);
						openedDevice->SetResolvedLatencies(params);
						if (!startImmediately)
						{
							openedDevice->_stream->FinishPreparation();
							if (report) report->Attempts.push_back(attempt);
							AudioDevice::LogLatencies("prepared-paused", params, settings);
							return openedDevice;
						}
						try
						{
							attempt.Started = openedDevice->Start();
							if (attempt.Started && !openedDevice->ResetRequested())
							{
								params = openedDevice->GetAudioStreamParams();
								if (report) { report->Attempts.push_back(attempt); report->StartedParams = params; }
								LogLatencies(reason, params, settings);
								params.PrintParams();
								return openedDevice;
							}
							attempt.Error = openedDevice->ResetRequested()
								? "Driver requested reset during start" : "stream did not start";
						}
						catch (const RtAudioError& err) { attempt.Error = err.getMessage(); }
					}
				}
				catch (const RtAudioError& err) { attempt.Error = err.getMessage(); }
				catch (const std::exception& err) { attempt.Error = err.what(); }
				catch (...) { attempt.Error = "stream preparation failed"; }
				LogLatencies(reason, params, settings, attempt.Error);
				if (openedDevice && !openedDevice->TryStop())
				{
					attempt.Error += "; backend teardown could not be confirmed";
					if (report) { report->Attempts.push_back(std::move(attempt)); report->TeardownUncertain = true; }
					return openedDevice;
				}
				std::cout << "[ASIO] failed id=" << attempt.DeviceId << " name=" << attempt.Name
					<< " opened=" << attempt.Opened << " reason=" << attempt.Error << std::endl;
				if (report) report->Attempts.push_back(std::move(attempt));
		}
	}
	}
	std::cout << "[ASIO] no stream started" << std::endl;
	return std::nullopt;
}

std::optional<unsigned int> AudioDevice::ValidateExactSelection(const AsioInventory& inventory,
	const io::UserConfig::AudioSettings& settings, std::string& error)
{
	error.clear();
	if (!inventory.EnumerationError.empty()) error = inventory.EnumerationError;
	else if (settings.BufSize == 0u || settings.SampleRate == 0u ||
		(settings.NumChannelsIn == 0u && settings.NumChannelsOut == 0u))
		error = "Audio requires a positive buffer/rate and at least one channel";
	if (!error.empty()) return std::nullopt;
	const AsioDeviceInfo* selected = nullptr;
	for (const auto& device : inventory.Devices)
		if (device.Name == settings.Name)
		{
			if (selected) { error = "Selected ASIO device name is ambiguous"; return std::nullopt; }
			selected = &device;
		}
	if (!selected) error = "Selected ASIO device is unavailable";
	else if (!selected->Probed) error = "Selected ASIO device could not be probed";
	else if (settings.NumChannelsIn > selected->InputChannels || settings.NumChannelsOut > selected->OutputChannels)
		error = "Selected channel count exceeds device channels";
	else if (std::find(selected->SampleRates.begin(), selected->SampleRates.end(), settings.SampleRate) ==
		selected->SampleRates.end()) error = "Selected sample rate is unavailable";
	if (!error.empty()) return std::nullopt;
	return selected->Id;
}
