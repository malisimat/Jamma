#pragma once

#include <algorithm>
#include <memory>
#include <vector>
#include "GuiElement.h"
#include "Tweakable.h"
#include "MultiAudioSource.h"
#include "MultiAudioSink.h"
#include "LoggingConfig.h"

namespace base
{
	enum SelectDepth
	{
		DEPTH_STATION,
		DEPTH_LOOPTAKE,
		DEPTH_LOOP
	};

	class JammableParams :
		public GuiElementParams,
		public TweakableParams
	{
	public:
		JammableParams() = default;
		explicit JammableParams(GuiElementParams gui) : GuiElementParams(gui) {}
		std::string Texture;
	};

	class Jammable :
		public GuiElement,
		public Tweakable,
		public MultiAudioSource
	{
	public:
		Jammable(JammableParams params,
			LoggingConfig loggingConfig = {}) :
			GuiElement(params),
			Tweakable({}),
			MultiAudioSource(),
			_selectDepth(DEPTH_STATION),
			_jammableParams(params),
			_loggingConfig(loggingConfig)
		{
		};

	public:
		virtual std::string ClassName() const override { return "Jammable"; }
		virtual SelectDepth Depth() const { return SelectDepth::DEPTH_STATION; }
		virtual MultiAudioPlugType MultiAudioPlug() const override { return MULTIAUDIOPLUG_BOTH; }
		virtual void Reset() { _selectDepth = DEPTH_STATION; }
		void SetLogging(const LoggingConfig& config) noexcept { _loggingConfig = config; }

		virtual void SetSelectDepth(SelectDepth depth)
		{
			_selectDepth = depth;

			for (const auto& child : _children)
			{
				if (auto jammable = std::dynamic_pointer_cast<Jammable>(child))
					jammable->SetSelectDepth(depth);
			}

		}
		virtual SelectDepth CurrentSelectDepth() const { return _selectDepth; }

	protected:
		virtual void _ArrangeChildren() {}

		// The owner serializes changes and each child occurs once per list.
		template <typename Child>
		static bool _ReconfigureChildVstFormats(const std::vector<std::shared_ptr<Child>>& committed,
			const std::vector<std::shared_ptr<Child>>& staged, float sampleRate, unsigned int blockSize)
		{
			for (const auto& child : committed)
				if (child && !child->ReconfigureVstFormat(sampleRate, blockSize)) return false;

			// A shared prefix has already been visited. Any remaining overlap
			// must be in the unmatched suffixes.
			const auto [committedSuffix, stagedSuffix] = std::mismatch(committed.begin(), committed.end(),
				staged.begin(), staged.end());
			for (auto it = stagedSuffix; it != staged.end(); ++it)
			{
				const auto& child = *it;
				if (child && std::find(committedSuffix, committed.end(), child) == committed.end()
					&& !child->ReconfigureVstFormat(sampleRate, blockSize)) return false;
			}
			return true;
		}

	protected:
		SelectDepth _selectDepth;
		JammableParams _jammableParams;
		LoggingConfig _loggingConfig;
	};
}