#pragma once

#include <vector>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include "AudioSource.h"
#include "MultiAudioSink.h"
#include "InterpolatedValue.h"
#include "GuiElement.h"
#include "Tweakable.h"
#include "../actions/GuiAction.h"
#include "../gui/GuiSlider.h"
#include "../gui/GuiVu.h"
#include "CaptureSourceMuteControl.h"

namespace audio
{
	class LiveInputMonitor;
	class ProgramFx;
	struct SendTap;

	class MixBehaviourParams {};

	class WireMixBehaviourParams : public MixBehaviourParams
	{
	public:
		WireMixBehaviourParams() {};
		WireMixBehaviourParams(const std::vector<unsigned int>& vec) :
			Channels(vec) {
		};

	public:
		std::vector<unsigned int> Channels;
	};

	class PanMixBehaviourParams : public MixBehaviourParams
	{
	public:
		std::vector<float> ChannelLevels;
	};

	class BounceMixBehaviourParams : public WireMixBehaviourParams {};

	class MergeMixBehaviourParams : public WireMixBehaviourParams {};

	typedef std::variant<MixBehaviourParams, WireMixBehaviourParams, PanMixBehaviourParams, BounceMixBehaviourParams, MergeMixBehaviourParams> BehaviourParams;

	class MixBehaviour
	{
	public:
		virtual void ApplyBlock(const std::shared_ptr<base::MultiAudioSink>& dest,
			const float* srcBuf,
			float fadeLevel,
			unsigned int numSamps,
			unsigned int startIndex) const {};

		virtual ~MixBehaviour() = default;
		virtual std::unique_ptr<const MixBehaviour> Clone(unsigned) const { return std::make_unique<MixBehaviour>(*this); }
		virtual BehaviourParams GetParams() const { return BehaviourParams(); }
		virtual void SetParams(BehaviourParams params) { }
		virtual void SetMaxChannels(unsigned int channels) { }
	};

	class WireMixBehaviour : public MixBehaviour
	{
	public:
		std::span<const unsigned> Outputs() const noexcept { return _mixParams.Channels; }
		WireMixBehaviour(WireMixBehaviourParams mixParams) :
			MixBehaviour()
		{
			_mixParams = mixParams;
		}

	public:
		std::unique_ptr<const MixBehaviour> Clone(unsigned) const override { return std::make_unique<WireMixBehaviour>(*this); }
		virtual void ApplyBlock(const std::shared_ptr<base::MultiAudioSink>& dest,
			const float* srcBuf,
			float fadeLevel,
			unsigned int numSamps,
			unsigned int startIndex) const override;

		virtual BehaviourParams GetParams() const { return _mixParams; }
		virtual void SetParams(BehaviourParams params)
		{
			if (auto* wireParams = std::get_if<audio::WireMixBehaviourParams>(&params)) {
				_mixParams.Channels = wireParams->Channels;
			}
		}
		virtual void SetMaxChannels(unsigned int chans)
		{
			_mixParams.Channels.erase(std::remove_if(_mixParams.Channels.begin(), _mixParams.Channels.end(),
				[chans](unsigned int val) { return val >= chans; }),
				_mixParams.Channels.end());
		}

	protected:
		// Shared helper for channel-iterated block writes (Wire, Bounce, Merge).
		static void _ApplyBlockToChannels(const std::shared_ptr<base::MultiAudioSink>& dest,
			std::span<const unsigned int> channels,
			const float* srcBuf,
			float fadeCurrent,
			float fadeNew,
			unsigned int numSamps,
			unsigned int startIndex);

		WireMixBehaviourParams _mixParams;
	};

	class PanMixBehaviour : public MixBehaviour
	{
	public:
		std::span<const float> Levels() const noexcept { return _mixParams.ChannelLevels; }
		PanMixBehaviour(PanMixBehaviourParams mixParams) :
			MixBehaviour()
		{
			_mixParams = mixParams;
		}

	public:
		std::unique_ptr<const MixBehaviour> Clone(unsigned inputChannels) const override;
		virtual void ApplyBlock(const std::shared_ptr<base::MultiAudioSink>& dest,
			const float* srcBuf,
			float fadeLevel,
			unsigned int numSamps,
			unsigned int startIndex) const override;

		virtual BehaviourParams GetParams() const { return _mixParams; }
		virtual void SetParams(BehaviourParams params)
		{
			if (auto* wireParams = std::get_if<audio::PanMixBehaviourParams>(&params)) {
				_mixParams.ChannelLevels = wireParams->ChannelLevels;
			}
		}
		virtual void SetMaxChannels(unsigned int chans)
		{
			if (_mixParams.ChannelLevels.size() > chans)
				_mixParams.ChannelLevels.resize(chans);
		}

	protected:
		PanMixBehaviourParams _mixParams;
		std::optional<unsigned> _preparedInputChannels;
	};

	class BounceMixBehaviour : public WireMixBehaviour
	{
	public:
		BounceMixBehaviour(BounceMixBehaviourParams mixParams) :
			WireMixBehaviour(mixParams)
		{
			_mixParams = mixParams;
		}

	public:
		std::unique_ptr<const MixBehaviour> Clone(unsigned) const override { return std::make_unique<BounceMixBehaviour>(*this); }
		virtual void ApplyBlock(const std::shared_ptr<base::MultiAudioSink>& dest,
			const float* srcBuf,
			float fadeLevel,
			unsigned int numSamps,
			unsigned int startIndex) const override;
	};

	class MergeMixBehaviour : public WireMixBehaviour
	{
	public:
		MergeMixBehaviour(MergeMixBehaviourParams mixParams) :
			WireMixBehaviour(mixParams)
		{
			_mixParams = mixParams;
		}

	public:
		std::unique_ptr<const MixBehaviour> Clone(unsigned) const override { return std::make_unique<MergeMixBehaviour>(*this); }
		virtual void ApplyBlock(const std::shared_ptr<base::MultiAudioSink>& dest,
			const float* srcBuf,
			float fadeLevel,
			unsigned int numSamps,
			unsigned int startIndex) const override;
		static void ApplyToChannels(const std::shared_ptr<base::MultiAudioSink>& dest,
			std::span<const unsigned int> channels, const float* srcBuf, float fadeLevel,
			unsigned int numSamps, unsigned int startIndex);
	};

	typedef std::variant<MixBehaviourParams, WireMixBehaviourParams, PanMixBehaviourParams, BounceMixBehaviourParams, MergeMixBehaviourParams> BehaviourParams;

	class AudioMixerParams :
		public base::GuiElementParams,
		public base::TweakableParams
	{
	public:
		AudioMixerParams() = default;

		AudioMixerParams(base::GuiElementParams params,
			base::TweakableParams tweakParams,
			BehaviourParams behaviour,
			gui::GuiSliderParams sliderParams) :
			base::GuiElementParams(params),
			base::TweakableParams(tweakParams),
			Behaviour(behaviour)
		{
		}

	public:
		BehaviourParams Behaviour = MixBehaviourParams{};
	};
	
	struct MixerBehaviourFactory
	{
		std::unique_ptr<MixBehaviour> operator()(MixBehaviourParams mixParams) const {
			return std::move(std::unique_ptr<MixBehaviour>());
		}
		std::unique_ptr<MixBehaviour> operator()(PanMixBehaviourParams panParams) const {
			return std::move(std::make_unique<PanMixBehaviour>(panParams));
		}
		std::unique_ptr<MixBehaviour> operator()(WireMixBehaviourParams wireParams) const {
			return std::move(std::make_unique<WireMixBehaviour>(wireParams));
		}
		std::unique_ptr<MixBehaviour> operator()(BounceMixBehaviourParams bounceParams) const {
			return std::move(std::make_unique<BounceMixBehaviour>(bounceParams));
		}
		std::unique_ptr<MixBehaviour> operator()(MergeMixBehaviourParams mergeParams) const {
			return std::move(std::make_unique<MergeMixBehaviour>(mergeParams));
		}
	};

	class AudioMixer :
		public base::GuiElement,
		public base::Tweakable
	{
	public:
		AudioMixer(AudioMixerParams params);

	public:
		static const double DefaultLevel;

		virtual std::string ClassName() const { return "AudioMixer"; }

		virtual actions::ActionResult OnAction(actions::GuiAction action) override;
		virtual bool Mute() override;
		virtual bool UnMute() override;
		bool IsMuted() const override;
		static constexpr double Silence = 0.0;
		// Bound off callback before recorded-take mixer publication; live mixers omit it.
		void SetStationMuteControl(const std::shared_ptr<const std::atomic<bool>>& control) noexcept;
		void InitialiseMuteBeforePlayback() noexcept;
		bool IsCaptureSourceMuted() const noexcept {
			return _captureSourceMuteControl &&
				(_captureSourceMuteControl->IsTransientMuted() ||
				 (_captureSourceMuteControl->IsReplacementMuted() &&
				  _replacementAuditionRevision.load(std::memory_order_acquire) !=
				  _captureSourceMuteControl->ReplacementRevision()));
		}
		bool AllowReplacementPlayback() noexcept;
		// Bind once on the job owner before this mixer is published to audio.
		void SetCaptureSourceMuteControl(const std::shared_ptr<const CaptureSourceMuteControl>& control) noexcept;

		double Level() const;
		double UnmutedLevel() const;
		std::uint64_t RoutingRevision() const noexcept { return _routingRevision.load(); }
		float UnmutedVelocityScale() const noexcept { return _unmutedVelocityScale.load(std::memory_order_acquire); }
		void SetUnmutedLevel(double level);
		void ResetGainAtAudioBoundary() noexcept
		{
			_unmutedVelocityScale.store(1.f, std::memory_order_release);
			_unmutedFadeTarget.store(DefaultLevel, std::memory_order_release);
		}
		BehaviourParams GetBehaviourParams() const
			{ return _behaviour ? _behaviour->GetParams() : BehaviourParams{}; }
		std::unique_ptr<const MixBehaviour> CopyBehaviour(unsigned inputChannels) const
			{ return _behaviour ? _behaviour->Clone(inputChannels) : std::make_unique<MixBehaviour>(); }
		void WriteBlock(const std::shared_ptr<base::MultiAudioSink>& dest,
			const float* srcBuf,
			unsigned int numSamps, const std::span<const unsigned int>* stationOutputs = nullptr,
			LiveInputMonitor* monitor = nullptr, const double* target = nullptr,
			const MixBehaviour* preparedBehaviour = nullptr, const SendTap* tap = nullptr);
		void Offset(unsigned int numSamps, const double* target = nullptr);
		void SetChannels(std::vector<unsigned int> channels);
		// Owner-side readback of wire and merge output routing.
		std::vector<unsigned int> RoutedOutputs() const;
		static std::vector<std::vector<unsigned long>> SaveOutputRoutes(std::span<const std::shared_ptr<AudioMixer>> mixers);
		static std::vector<double> SaveBusLevels(std::span<const std::shared_ptr<AudioMixer>> mixers);
		void SetMaxChannels(unsigned int channels);
		void SetBehaviour(std::unique_ptr<MixBehaviour> behaviour);
		void ExchangeBehaviour(std::unique_ptr<MixBehaviour>& behaviour) noexcept;

		// VU meter (owned by this mixer; value updated in WriteBlock).
		void SetVuVisible(bool visible);
		void DrawVu(base::DrawContext& ctx, utils::Size2d sliderSize);
		// Called from hot audio path when WriteBlock is bypassed (e.g. master mixer).
		void UpdateVu(float peak, unsigned int numSamps);
		float VuPeakLevel() const noexcept;
		float VuLevel() const noexcept;
		float VuHoldLevel() const noexcept;

	protected:
		virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		virtual void _ReleaseResources() override;

	protected:
		static const utils::Size2d _Gap;
		static const utils::Size2d _DragGap;
		static const utils::Size2d _DragSize;

		std::atomic<std::uint64_t> _routingRevision{0u};
		std::atomic<double> _unmutedFadeTarget;
		std::atomic<float> _unmutedVelocityScale{1.0f};
		static_assert(std::atomic<double>::is_always_lock_free);
		// Immutable after publication. Job/UI publish flags and desired level;
		// audio alone mutates the fade, then publishes its current level per block.
		std::shared_ptr<const CaptureSourceMuteControl> _captureSourceMuteControl;
		std::shared_ptr<const std::atomic<bool>> _stationMuteControl;
		std::atomic<std::uint64_t> _replacementAuditionRevision{0u};
		double _appliedFadeTarget = DefaultLevel; // Audio owner only after publication.
		std::atomic<double> _publishedFadeLevel{ DefaultLevel };
		void _ApplyFadeTargetAtAudioBoundary(const double* resolved) noexcept;
		std::unique_ptr<MixBehaviour> _behaviour;
		std::unique_ptr<InterpolatedValue> _fade;
		gui::GuiVu _vu;
	};
}
