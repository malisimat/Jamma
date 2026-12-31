#include "ChildSend.h"
#include "PlaybackDelay.h"

using namespace audio;

ChildSend::Buffer::Buffer(unsigned channels, unsigned delay) : Buses(channels), Delay(delay)
{
	for (auto& bus : Buses) bus.Samples.resize(constants::MaxBlockSize + delay);
	Bytes = static_cast<size_t>(channels) * (constants::MaxBlockSize + delay) * sizeof(float);
	_bytes.fetch_add(Bytes);
}

ChildSend::Buffer::~Buffer() { _bytes.fetch_sub(Bytes); }

void ChildSend::Prepare(size_t channels, unsigned delay, unsigned reported)
{
	_buffer.collect();
	const auto old = _buffer.load();
	if (old && old->Buses.size() == channels && old->Delay == delay && old->Reported == reported) return;
	constexpr size_t limit = 64u * 1024u * 1024u;
	if (channels && channels <= io::JamFile::MaxAudioRouteChannels && delay <= PlaybackDelay::MaxDelaySamps &&
		channels * (constants::MaxBlockSize + delay) * sizeof(float) <= limit - std::min(limit, _bytes.load()))
	{
		try
		{
			auto next = std::make_shared<Buffer>(static_cast<unsigned>(channels), delay);
			next->Reported = reported;
			_buffer.store(std::move(next));
			return;
		}
		catch (const std::bad_alloc&) {}
	}
	if (old) _buffer.store(nullptr);
}

ChildSend::Lease ChildSend::Begin(ProgramFx* fx, unsigned frames, unsigned latency) const noexcept
{
	if (!fx || !frames || frames > constants::MaxBlockSize) return {};
	auto buffer = _buffer.borrow();
	if (!buffer || buffer->Reported != latency) return {};
	const auto serial = fx->BlockSerial();
	// A paused reset can replace the wet rack without skipping a block.
	const bool reset = buffer->LastBlock + 1 != serial || buffer->Epoch != fx->SendEpoch();
	buffer->Epoch = fx->SendEpoch();
	for (auto& bus : buffer->Buses)
	{
		bus.Written = false;
		if (reset) bus.Tail = bus.Valid = 0;
	}
	buffer->LastBlock = serial;
	buffer->Fx = fx;
	buffer->Frames = frames;
	return buffer;
}

float* ChildSend::Buffer::Input(unsigned index) noexcept
{
	if (index >= Buses.size()) return nullptr;
	auto& bus = Buses[index];
	if (!bus.Written)
	{
		std::fill_n(bus.Samples.data(), Frames, 0.f);
		bus.Written = true;
	}
	return bus.Samples.data();
}

const float* ChildSend::Buffer::Output(unsigned index) noexcept
{
	if (index >= Buses.size()) return nullptr;
	auto& bus = Buses[index];
	if (!bus.Written && !bus.Tail) { bus.Valid = 0; return nullptr; }
	if (!Delay) return bus.Samples.data();
	if (bus.Written) bus.Tail = Delay;
	else
	{
		bus.Tail -= std::min(bus.Tail, Frames);
		std::fill_n(bus.Samples.data(), Frames, 0.f);
	}
	auto* history = bus.Samples.data() + constants::MaxBlockSize;
	for (unsigned i = 0; i < Frames; ++i)
	{
		std::swap(bus.Samples[i], history[bus.Write]);
		if (bus.Valid < Delay) { ++bus.Valid; bus.Samples[i] = 0; }
		if (++bus.Write == Delay) bus.Write = 0;
	}
	return bus.Samples.data();
}

void SendTap::Write(unsigned bus, const float* samples, float gain, unsigned frames,
	unsigned offset, const float* fades, float route) const noexcept
{
	auto* output = Parent ? Parent->Input(bus) : Fx->ProgramChannel(bus);
	if (!output) return;
	for (unsigned i = 0; i < frames; ++i)
	{
		const auto frame = i + offset;
		const float parentGain = Own ? Fx->SourceGain(frame) : 0.f;
		const float direct = Own ? samples[i] * gain * parentGain : 0.f;
		// Give the isolated mix the share of the handoff the parent has released.
		// Identical material can never receive more than one full send.
		const float child = Children ? Children[frame] * (1.f - parentGain) * Master * (fades ? fades[i] : gain) : 0.f;
		output[frame] += (direct + child) * route;
	}
}
