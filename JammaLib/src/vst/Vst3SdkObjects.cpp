///////////////////////////////////////////////////////////
//
// Author 2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#ifdef JAMMA_VST3_ENABLED
#include "Vst3SdkObjects.h"
#include "Vst3Plugin.h"
#include "Vst3ProcessBuffers.h"
#include <algorithm>
#include <cstring>
#include <limits>

namespace vst::vst3
{
	using namespace Steinberg;
	using namespace Steinberg::Vst;

	HostPlugFrame::HostPlugFrame() { FUNKNOWN_CTOR }
	HostPlugFrame::~HostPlugFrame() noexcept { FUNKNOWN_DTOR }

	void HostPlugFrame::SetHostWindow(HWND hostWindow) noexcept
	{
		_hostWindow = hostWindow;
		_frameWindow = hostWindow ? GetAncestor(hostWindow, GA_ROOT) : nullptr;
		if (!_frameWindow)
			_frameWindow = hostWindow;
	}

	tresult PLUGIN_API HostPlugFrame::resizeView(IPlugView* view, ViewRect* newSize)
	{
		if (!view || !newSize || !_hostWindow)
			return kInvalidArgument;

		const auto width = std::max<int32>(0, newSize->getWidth());
		const auto height = std::max<int32>(0, newSize->getHeight());

		if (_frameWindow)
		{
			RECT frameRect{ 0, 0, width, height };
			const auto style = static_cast<DWORD>(GetWindowLongPtr(_frameWindow, GWL_STYLE));
			const auto exStyle = static_cast<DWORD>(GetWindowLongPtr(_frameWindow, GWL_EXSTYLE));
			AdjustWindowRectEx(&frameRect, style, FALSE, exStyle);

			SetWindowPos(_frameWindow,
				nullptr,
				0,
				0,
				frameRect.right - frameRect.left,
				frameRect.bottom - frameRect.top,
				SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
		}

		if (_hostWindow != _frameWindow)
		{
			SetWindowPos(_hostWindow,
				nullptr,
				0,
				0,
				width,
				height,
				SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
		}

		return view->onSize(newSize);
	}


	HostComponentHandler::HostComponentHandler() { FUNKNOWN_CTOR }
	HostComponentHandler::~HostComponentHandler() noexcept { FUNKNOWN_DTOR }

	void HostComponentHandler::SetOwner(Vst3Plugin* owner) noexcept
	{
		_owner = owner;
	}

	tresult PLUGIN_API HostComponentHandler::beginEdit(ParamID id)
	{
		if (_owner)
			_owner->OnBeginEdit(static_cast<std::uint32_t>(id));
		return kResultOk;
	}

	tresult PLUGIN_API HostComponentHandler::performEdit(ParamID id, ParamValue valueNormalized)
	{
		if (_owner)
			_owner->OnControllerEdit(static_cast<std::uint32_t>(id), static_cast<float>(valueNormalized));
		return kResultOk;
	}

	tresult PLUGIN_API HostComponentHandler::endEdit(ParamID id)
	{
		if (_owner)
			_owner->OnEndEdit(static_cast<std::uint32_t>(id));
		return kResultOk;
	}

	tresult PLUGIN_API HostComponentHandler::restartComponent(int32 flags)
	{
		if (_owner)
			_owner->OnRestartComponent(static_cast<std::int32_t>(flags));
		return kResultOk;
	}


	MemoryIBStream::MemoryIBStream() noexcept { FUNKNOWN_CTOR }
	MemoryIBStream::~MemoryIBStream() noexcept { FUNKNOWN_DTOR }

	MemoryIBStream::MemoryIBStream(const std::uint8_t* data, std::size_t size) : MemoryIBStream()
	{
		if (data && size > 0)
			_data.assign(data, data + size);
	}

	tresult PLUGIN_API MemoryIBStream::read(void* buffer, int32 numBytes, int32* numBytesRead)
	{
		if (numBytesRead)
			*numBytesRead = 0;

		if (numBytes < 0 || (numBytes > 0 && !buffer) || _position < 0)
			return kInvalidArgument;

		if (numBytes == 0)
			return kResultOk;

		const auto pos = static_cast<std::size_t>(_position);
		if (pos >= _data.size())
			return kResultOk; // At/past EOF: zero bytes read is a valid short read.

		const auto available = _data.size() - pos;
		const auto toRead = (std::min)(static_cast<std::size_t>(numBytes), available);
		std::memcpy(buffer, _data.data() + pos, toRead);
		_position += static_cast<int64>(toRead);
		if (numBytesRead)
			*numBytesRead = static_cast<int32>(toRead);
		return kResultOk;
	}

	tresult PLUGIN_API MemoryIBStream::write(void* buffer, int32 numBytes, int32* numBytesWritten)
	{
		if (numBytesWritten)
			*numBytesWritten = 0;

		if (numBytes < 0 || (numBytes > 0 && !buffer) || _position < 0)
			return kInvalidArgument;

		if (numBytes == 0)
			return kResultOk;

		const auto pos = static_cast<std::size_t>(_position);
		const auto count = static_cast<std::size_t>(numBytes);
		if (pos > (std::numeric_limits<std::size_t>::max)() - count)
			return kInvalidArgument; // Checked-add overflow guard.

		const auto required = pos + count;
		if (_data.size() < required)
			_data.resize(required);

		std::memcpy(_data.data() + pos, buffer, count);
		_position += static_cast<int64>(count);
		if (numBytesWritten)
			*numBytesWritten = numBytes;
		return kResultOk;
	}

	tresult PLUGIN_API MemoryIBStream::seek(int64 pos, int32 mode, int64* result)
	{
		int64 newPos = 0;
		switch (mode)
		{
		case IBStream::kIBSeekSet:
			newPos = pos;
			break;
		case IBStream::kIBSeekCur:
			if ((pos > 0 && _position > (std::numeric_limits<int64>::max)() - pos)
				|| (pos < 0 && _position < (std::numeric_limits<int64>::min)() - pos))
				return kInvalidArgument; // Checked-add overflow guard.
			newPos = _position + pos;
			break;
		case IBStream::kIBSeekEnd:
		{
			const auto size = static_cast<int64>(_data.size());
			if (pos > 0 && size > (std::numeric_limits<int64>::max)() - pos)
				return kInvalidArgument;
			newPos = size + pos;
			break;
		}
		default:
			return kInvalidArgument;
		}

		if (newPos < 0)
			return kInvalidArgument;

		_position = newPos;
		if (result)
			*result = _position;
		return kResultOk;
	}

	tresult PLUGIN_API MemoryIBStream::tell(int64* pos)
	{
		if (!pos)
			return kInvalidArgument;
		*pos = _position;
		return kResultOk;
	}


	IMPLEMENT_FUNKNOWN_METHODS(HostPlugFrame, IPlugFrame, IPlugFrame::iid)
	IMPLEMENT_FUNKNOWN_METHODS(HostComponentHandler, IComponentHandler, IComponentHandler::iid)
	IMPLEMENT_FUNKNOWN_METHODS(FixedEventList, IEventList, IEventList::iid)
	IMPLEMENT_FUNKNOWN_METHODS(FixedParamValueQueue, IParamValueQueue, IParamValueQueue::iid)
	IMPLEMENT_FUNKNOWN_METHODS(FixedParameterChanges, IParameterChanges, IParameterChanges::iid)
	IMPLEMENT_FUNKNOWN_METHODS(MemoryIBStream, IBStream, IBStream::iid)
}
#endif
