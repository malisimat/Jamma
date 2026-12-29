#include "PerformanceKnobs.h"
#include "../engine/Station.h"

using namespace midi;

bool KnobInput::Matches(std::string_view device, const MidiEvent& event) const noexcept
{
	return !Device.empty() && Device == device && Channel == event.Channel() && CC == event.data1;
}

std::uint64_t KnobPort::Compile(const KnobProfile& profile, std::string_view device, bool learn)
{
	std::uint64_t result = learn ? 1ull << 48 : 0;
	for (unsigned int i = 0; i < profile.size(); ++i)
		if (!profile[i].Device.empty() && device == profile[i].Device)
			result |= (1ull + profile[i].Channel * 128u + profile[i].CC) << (12 * i);
	return result;
}

bool KnobPort::Route(const MidiEvent& event, std::atomic<std::uint64_t>& sequence, bool insert) noexcept
{
	if (event.MessageType() != 0xb0 || event.data1 >= 128 || event.data2 >= 128) return false;
	const auto lookup = Lookup.load(std::memory_order_acquire);
	if (!lookup) return false;
	const auto key = 1u + event.Channel() * 128u + event.data1;
	auto i = 0u;
	while (i < 4 && ((lookup >> (12 * i)) & 4095u) != key) ++i;
	if (i == 4 && !(lookup >> 48)) return false;
	const auto serial = sequence.fetch_add(1) + 1;
	if (!Events.Push({event, serial, insert}) && i < 4)
		Overflow[i].store((serial << 24) | (std::uint64_t{key} << 8) | event.data2);
	// Learning observes unreserved CCs without stealing trigger or pedal releases.
	return i < 4;
}

bool PerformanceKnobs::Conflict(const KnobInput& input, const io::RigFile& rig)
{
	if (input.CC == 64 || input.CC >= 120 || input.Channel >= 16) return true;
	for (const auto& trigger : rig.Triggers)
		for (const auto* group : {&trigger.ControlBindings.Activate, &trigger.ControlBindings.Ditch})
			for (const auto& binding : *group)
				if (binding.Source == io::RigFile::BindingSource::Midi && binding.Device == input.Device)
					for (const auto& edge : {binding.Press, binding.Release})
						if (edge.Kind == io::RigFile::CC && edge.Code == input.CC &&
							(!edge.Channel || *edge.Channel == input.Channel || rig.User.Midi.ChannelOverrideTriggers)) return true;
	return false;
}

void PerformanceKnobs::RackChanged()
{
	ResetPickup();
	const auto rack = _fx ? _fx->Current() : nullptr;
	for (auto& job : _jobs)
	{
		if (job.Kind != Job::Parameter) continue;
		job.Plugin.reset();
		if (!rack) continue;
		for (std::size_t i = 0; i < rack->Chain->NumPlugins(); ++i)
		{
			const auto plugin = rack->Chain->GetPlugin(i);
			if (!plugin || plugin->StateId() != job.PluginId) continue;
			const auto control = plugin->Describe(job.Index);
			if (control && control->Class == job.Class && control->Name == job.Name) job.Plugin = plugin;
		}
	}
}

void PerformanceKnobs::ResetPickup()
{
	_fence = Fence();
	for (auto& pos : _positions) pos.Picked = false;
}

void PerformanceKnobs::ChangedPorts()
{
	if (_setup) Status = "Devices changed - learn cancelled";
	_setup = false;
	_positions = {};
	ResetPickup();
}

void PerformanceKnobs::Command(unsigned int action, const io::RigFile* rig)
{
	if (action == 0) { _draft = {}; _learn = 0; _setup = true; Status = "Turn K1 - CC only"; }
	else if (action == 1 && _setup && _learn) { _draft[--_learn] = {}; Status = "Turn K" + std::to_string(_learn + 1); }
	else if (action == 2) { _setup = false; Status = "Setup cancelled"; }
	else if (action == 3) { _draft = _profile; _learn = 4; _setup = true; Status = "Test - check raw CC and direction"; }
	else if (action == 4 && _setup && _learn == 4)
	{
		for (const auto& input : _draft)
			if (input.Device.empty() || !rig || Conflict(input, *rig)) { Status = "Missing CC or trigger conflict"; return; }
		_profile = _draft;
		_setup = false;
		Status = "Applied - Save rig as default";
	}
	else if (_setup && action >= 5 && action < 17)
	{
		auto& input = _draft[(action - 5) / 3];
		switch ((action - 5) % 3)
		{
		case 0: input.Encoding = static_cast<KnobInput::Mode>((static_cast<int>(input.Encoding) + 1) % 3); break;
		case 1: input.Invert = !input.Invert; break;
		case 2: input.Sensitivity = input.Sensitivity >= 4.f ? 0.25f : input.Sensitivity * 2.f; break;
		}
	}
	ResetPickup();
}

void PerformanceKnobs::Select(const std::vector<std::weak_ptr<engine::Station>>& sources, bool routed)
{
	if (routed == _routed && std::equal(sources.begin(), sources.end(), _sources.begin(), _sources.end(),
		[](const auto& a, const auto& b) { return a.lock() == b.lock(); })) return;
	_sources = sources;
	_routed = routed;
	ResetPickup();
}

void PerformanceKnobs::UseLastTouch(unsigned int knob, bool low, bool high)
{
	if (!_fx || knob >= 4) return;
	const auto rack = _fx->Current();
	Status = "Touch an automatable FX editor control";
	if (!rack) return;
	for (std::size_t i = 0; i < rack->Chain->NumPlugins(); ++i)
	{
		const auto plugin = rack->Chain->GetPlugin(i);
		if (!plugin) continue;
		const auto parameter = plugin->LastGesture();
		if (!parameter) continue;
		Assignment next{Job::Parameter, 0, 1, plugin, parameter->Id, parameter->Name, parameter->Class, plugin->StateId()};
		if (low || high)
		{
			const auto& prior = _jobs[knob];
			if (prior.Plugin.lock() != plugin || prior.Index != parameter->Id) { Status = "Touch the same parameter"; return; }
			const auto value = plugin->Observed(parameter->Id);
			if (!value) return;
			next.Low = low ? *value : prior.Low;
			next.High = high ? *value : prior.High;
			if (next.Low == next.High) { Status = "Choose distinct endpoints"; return; }
		}
		Status = plugin->Name() + " / " + next.Name + " " + std::to_string(next.Low) + " to " + std::to_string(next.High);
		SetJob(knob, std::move(next));
		return;
	}
}

void PerformanceKnobs::SetJob(unsigned int knob, Assignment job)
{
	if (knob >= 4) return;
	const auto confirmed = std::exchange(_moveTo, std::nullopt);
	for (unsigned int i = 0; i < 4; ++i)
	{
		const auto& other = _jobs[i];
		if (i == knob || other.Kind != job.Kind || job.Kind == Job::Off) continue;
		if (job.Kind == Job::Parameter && (other.PluginId != job.PluginId || other.Index != job.Index)) continue;
		if (confirmed != 4 * i + knob)
		{
			_moveTo = 4 * i + knob;
			Status = "Repeat to move from K" + std::to_string(i + 1);
			return;
		}
		Status = "Moved to K" + std::to_string(knob + 1);
	}
	for (unsigned int i = 0; i < 4; ++i)
	{
		auto& prior = _jobs[i];
		if (i != knob && !(prior.Kind == job.Kind && (job.Kind == Job::Send || job.Kind == Job::Trim ||
			(job.Kind == Job::Parameter && prior.PluginId == job.PluginId && prior.Index == job.Index)))) continue;
		if (const auto old = prior.Plugin.lock()) old->CancelControl(i);
		prior = {};
	}
	_jobs[knob] = std::move(job);
	ResetPickup();
}

std::optional<float> PerformanceKnobs::Value(unsigned int knob) const
{
	if (!_fx || knob >= 4) return {};
	const auto rack = _fx->Current();
	if (!rack || !rack->Chain->NumPlugins() || rack->Killed.load() || _fx->Fault.load()) return {};
	switch (_jobs[knob].Kind)
	{
	case Job::Send:
		if (_routed && !_sources.empty()) if (auto s = _sources.front().lock()) return std::sqrt(s->FxSend.Value());
		break;
	case Job::Trim: return _fx->Trim.Value();
	case Job::Parameter:
	{
		const auto& job = _jobs[knob];
		const auto plugin = job.Plugin.lock();
		if (!plugin || !rack->Chain->ContainsPlugin(plugin.get()) || !plugin->Describe(job.Index)) return {};
		if (const auto pending = plugin->PendingControl(knob, job.Index))
			return std::clamp((*pending - job.Low) / (job.High - job.Low), 0.f, 1.f);
		const auto value = plugin->Observed(job.Index);
		if (value && job.Low != job.High) return std::clamp((*value - job.Low) / (job.High - job.Low), 0.f, 1.f);
		break;
	}
	default: break;
	}
	return {};
}

void PerformanceKnobs::Move(unsigned int knob, float travel, bool relative, std::uint32_t sample, bool insert, bool hardware)
{
	if (!hardware && knob < 4) _positions[knob].Picked = false;
	const auto before = Value(knob);
	if (!before) return;
	const auto apply = [&](audio::SendGain& gain, bool square) {
		const float prior = square ? std::sqrt(gain.Value()) : gain.Value();
		const float next = std::clamp(relative ? prior + travel : travel, 0.f, 1.f);
		gain.Schedule(square ? next * next : next, sample, insert);
	};
	if (_jobs[knob].Kind == Job::Parameter)
	{
		const auto& job = _jobs[knob];
		const auto plugin = job.Plugin.lock();
		if (!plugin) return;
		const auto mapped = std::clamp(relative ? *before + travel : travel, 0.f, 1.f);
		plugin->QueueControl(knob, job.Index, job.Low + mapped * (job.High - job.Low));
		_positions[knob].Expected = mapped;
		return;
	}
	if (_jobs[knob].Kind == Job::Trim) apply(_fx->Trim, false);
	else for (const auto& item : _sources)
		if (auto s = item.lock(); s && !s->MembershipRemoving()) apply(s->FxSend, true);
	_positions[knob].Expected = Value(knob).value_or(*before);
}

void PerformanceKnobs::Receive(std::string_view id, const KnobPort::Tick& tick, const io::RigFile* rig)
{
	if (tick.Sequence <= _fence) return;
	const auto& event = tick.Event;
	const auto& profile = _setup ? _draft : _profile;
	unsigned int i = 0;
	while (i < 4 && !profile[i].Matches(id, event)) ++i;
	if (i == 4 && Learning())
	{
		KnobInput input{std::string(id), event.Channel(), event.data1};
		if (!rig || Conflict(input, *rig)) { Status = "Reserved pedal, channel mode or trigger"; return; }
		_positions[_learn].Raw = event.data2;
		_draft[_learn++] = std::move(input);
		Status = _learn < 4 ? "Turn K" + std::to_string(_learn + 1) : "Test all four, then Apply";
		return;
	}
	if (i == 4) return;
	auto& pos = _positions[i];
	const auto& input = profile[i];
	const int previous = std::exchange(pos.Raw, event.data2);
	if (_setup) return;
	const auto current = Value(i);
	if (!current) { pos.Picked = false; return; }
	if (input.Encoding != KnobInput::Mode::Absolute)
	{
		const int delta = input.Encoding == KnobInput::Mode::Offset64 ? pos.Raw - 64 : pos.Raw < 64 ? pos.Raw : pos.Raw - 128;
		if (delta) Move(i, static_cast<float>(input.Invert ? -delta : delta) * input.Sensitivity / 127.f, true, event.sampleOffset, tick.Insert, true);
		return;
	}
	const auto mapped = [&](int raw) { return static_cast<float>(input.Invert ? 127 - raw : raw) / 127.f; };
	const float value = mapped(pos.Raw);
	if (pos.Picked && std::abs(*current - pos.Expected) > 1.e-5f) pos.Picked = false;
	if (!pos.Picked)
	{
		const bool bottom = _jobs[i].Kind == Job::Send && *current == 0;
		const bool crossed = previous >= 0 && (mapped(previous) - *current) * (value - *current) <= 0;
		if (bottom ? value != 0 : !crossed && std::abs(value - *current) > 1.001f / 127.f) return;
		pos.Picked = true;
		pos.Expected = *current;
		return;
	}
	if (previous != pos.Raw) Move(i, value, false, event.sampleOffset, tick.Insert, true);
}

std::string PerformanceKnobs::DeviceLabel(unsigned int knob) const
{
	const auto& input = (_setup ? _draft : _profile)[knob];
	const auto& pos = _positions[knob];
	const char* modes[] = {"Abs", "2s", "Off64"};
	return "K" + std::to_string(knob + 1) + " " + (input.Device.empty() ? "unassigned" :
		input.Device + " ch" + std::to_string(input.Channel + 1) + " CC" + std::to_string(input.CC) +
		" " + modes[static_cast<int>(input.Encoding)] + (input.Invert ? " -" : " +") +
		std::to_string(input.Sensitivity).substr(0, 4) + " raw " + std::to_string(pos.Raw));
}

std::string PerformanceKnobs::Description(unsigned int i) const
{
	const auto& job = _jobs[i];
	std::string label = "K" + std::to_string(i + 1) + " ";
	if (job.Kind == Job::Off) return label + "Off";
	label += job.Kind == Job::Send ? "Send" : job.Kind == Job::Trim ? "Trim" : job.Name;
	const auto value = Value(i);
	if (!value) return label + " -";
	const auto& pos = _positions[i];
	label += " " + std::to_string(static_cast<int>(*value * 100 + 0.5f)) + "%";
	if (!_profile[i].Device.empty() && !pos.Connected) return label + " offline";
	if (!pos.Picked && pos.Raw >= 0 && _profile[i].Encoding == KnobInput::Mode::Absolute)
		label += pos.Raw / 127.f < (_profile[i].Invert ? 1.f - *value : *value) ? " up" : " down";
	if (pos.Raw >= 0) label += " @" + std::to_string(pos.Raw);
	return label;
}
