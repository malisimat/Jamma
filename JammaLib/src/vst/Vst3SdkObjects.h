///////////////////////////////////////////////////////////
//
// Author 2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#pragma once

#ifdef JAMMA_VST3_ENABLED
#include <cstddef>
#include <cstdint>
#include <vector>
#include <windows.h>
#include "vst3sdk/pluginterfaces/base/ibstream.h"
#include "vst3sdk/pluginterfaces/gui/iplugview.h"
#include "vst3sdk/pluginterfaces/vst/ivsteditcontroller.h"

namespace vst
{
	class Vst3Plugin;
}

namespace vst::vst3
{
	class HostPlugFrame final : public Steinberg::IPlugFrame
	{
	public:
		HostPlugFrame();
		~HostPlugFrame() noexcept;

		void SetHostWindow(HWND hostWindow) noexcept;
		Steinberg::tresult PLUGIN_API resizeView(Steinberg::IPlugView* view, Steinberg::ViewRect* newSize) override;
		DECLARE_FUNKNOWN_METHODS

	private:
		HWND _hostWindow = nullptr;
		HWND _frameWindow = nullptr;
	};

	class HostComponentHandler final : public Steinberg::Vst::IComponentHandler
	{
	public:
		HostComponentHandler();
		~HostComponentHandler() noexcept;

		void SetOwner(Vst3Plugin* owner) noexcept;
		Steinberg::tresult PLUGIN_API beginEdit(Steinberg::Vst::ParamID id) override;
		Steinberg::tresult PLUGIN_API performEdit(Steinberg::Vst::ParamID id, Steinberg::Vst::ParamValue valueNormalized) override;
		Steinberg::tresult PLUGIN_API endEdit(Steinberg::Vst::ParamID id) override;
		Steinberg::tresult PLUGIN_API restartComponent(Steinberg::int32 flags) override;
		DECLARE_FUNKNOWN_METHODS

	private:
		Vst3Plugin* _owner = nullptr;
	};

	// Owned state bytes. Only used by the non-realtime preset read and write paths.
	class MemoryIBStream final : public Steinberg::IBStream
	{
	public:
		MemoryIBStream() noexcept;
		MemoryIBStream(const std::uint8_t* data, std::size_t size);
		~MemoryIBStream() noexcept;

		MemoryIBStream(const MemoryIBStream&) = delete;
		MemoryIBStream& operator=(const MemoryIBStream&) = delete;

		const std::vector<std::uint8_t>& Data() const noexcept { return _data; }
		Steinberg::tresult PLUGIN_API read(void* buffer, Steinberg::int32 numBytes, Steinberg::int32* numBytesRead) override;
		Steinberg::tresult PLUGIN_API write(void* buffer, Steinberg::int32 numBytes, Steinberg::int32* numBytesWritten) override;
		Steinberg::tresult PLUGIN_API seek(Steinberg::int64 pos, Steinberg::int32 mode, Steinberg::int64* result) override;
		Steinberg::tresult PLUGIN_API tell(Steinberg::int64* pos) override;
		DECLARE_FUNKNOWN_METHODS

	private:
		std::vector<std::uint8_t> _data;
		Steinberg::int64 _position = 0;
	};
}
#endif
