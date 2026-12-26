#include "stdafx.h"
#include "VstEditorWindowManager.h"
#include <algorithm>
#include <iostream>
#include <optional>
#include "../utils/PathUtils.h"

using namespace engine;

namespace vst
{
	VstEditorWindowManager::~VstEditorWindowManager()
	{
		CloseAllVstEditorWindows();
	}

	void VstEditorWindowManager::CloseAllVstEditorWindows()
	{
		std::vector<std::shared_ptr<graphics::VstEditorWindow>> windows;
		{
			std::scoped_lock lock(_vstEditorWindowsMutex);
			++_closeAllDepth;
			for (const auto& window : _vstEditorWindows) _closingEditorWindows.push_back(window);
			windows = std::move(_vstEditorWindows);
			_vstEditorWindows.clear();
			_cancelledEditorOpens = _pendingEditorOpens;
		}

		for (auto& window : windows)
		{
			if (window)
				window->Destroy();
		}
		{
			std::scoped_lock lock(_vstEditorWindowsMutex);
			--_closeAllDepth;
		}
		PruneClosedVstEditorWindows();
	}

	void VstEditorWindowManager::PruneClosedVstEditorWindows()
	{
		std::vector<std::shared_ptr<graphics::VstEditorWindow>> retired;
		{
			std::scoped_lock lock(_vstEditorWindowsMutex);
			for (auto& window : _vstEditorWindows)
				if (window && !window->IsOpen() && !window->IsClosing()) retired.push_back(std::move(window));
			std::erase_if(_vstEditorWindows, [](const auto& window) { return !window; });
			std::erase_if(_closingEditorWindows, [](const auto& window) { return window.expired(); });
		}
		// Releasing the last plugin reference can run third-party teardown.
		// Keep it outside the manager mutex, even for an already closed HWND.
	}

	actions::ActionResult VstEditorWindowManager::EatAction()
	{
		actions::ActionResult res;
		res.IsEaten = true;
		res.ResultType = actions::ACTIONRESULT_DEFAULT;
		return res;
	}

	void VstEditorWindowManager::SetLogging(base::LoggingConfig config) noexcept
	{
		_loggingConfig = std::move(config);
	}

	actions::ActionResult VstEditorWindowManager::HandleVstEditorOpen(const std::shared_ptr<base::GuiElement>& hovering,
		base::SelectDepth depth,
		const std::vector<std::shared_ptr<Station>>& stations)
	{
		PruneClosedVstEditorWindows();

		if (_loggingConfig.Ui == "verbose")
		{
			auto hoverStation = std::dynamic_pointer_cast<Station>(hovering);
			std::cout << "VST editor open: hovering=" << (hoverStation ? "Station '" + hoverStation->Name() + "'" : hovering ? "non-station" : "null") << ", depth=" << static_cast<int>(depth) << std::endl;
		}

		if (_TryOpenVstEditorForHover(hovering))
			return EatAction();

		for (const auto& station : stations)
		{
			if (_TryOpenVstEditorForStation(station))
				return EatAction();
		}

		std::cout << "VST editor open: no loaded plugin found" << std::endl;
		return actions::ActionResult::NoAction();
	}

	bool VstEditorWindowManager::OpenVstEditorForPlugin(const std::shared_ptr<vst::IVstPlugin>& plugin)
	{
		const auto ownedPlugin = plugin;
		if (!ownedPlugin || ownedPlugin->FrozenForEdit.load() || !ownedPlugin->IsLoaded())
			return false;

		// Only inspect ownership under the mutex. Native activation and plugin
		// close calls can synchronously pump messages back into this manager.
		struct PendingOpenRelease
		{
			std::mutex& Mutex;
			std::vector<const IVstPlugin*>& Pending;
			std::vector<const IVstPlugin*>& Cancelled;
			const IVstPlugin* Plugin;
			~PendingOpenRelease()
			{
				std::scoped_lock lock(Mutex);
				std::erase(Pending, Plugin);
				std::erase(Cancelled, Plugin);
			}
		};
		HWND existingHwnd = nullptr;
		std::shared_ptr<graphics::VstEditorWindow> existingEditor;
		{
			std::scoped_lock lock(_vstEditorWindowsMutex);
			if (_closeAllDepth != 0u) return false;
			for (const auto& weakWindow : _closingEditorWindows)
				if (const auto window = weakWindow.lock(); window && window->Plugin().get() == ownedPlugin.get())
					return false;
			for (const auto& window : _vstEditorWindows)
				if (window && window->Plugin().get() == ownedPlugin.get() && window->IsClosing())
					return false;
			if (std::find(_pendingEditorOpens.begin(), _pendingEditorOpens.end(), ownedPlugin.get()) != _pendingEditorOpens.end())
				return false; // The original request owns creation until it returns.
			_pendingEditorOpens.push_back(ownedPlugin.get());
			for (const auto& window : _vstEditorWindows)
				if (window && window->IsOpen() && window->Plugin().get() == ownedPlugin.get())
				{
					existingHwnd = window->EditorHwnd();
					existingEditor = window;
					break;
				}
		}
		PendingOpenRelease pendingRelease{_vstEditorWindowsMutex, _pendingEditorOpens, _cancelledEditorOpens, ownedPlugin.get()};
		if (existingHwnd)
		{
			if (IsIconic(existingHwnd)) ShowWindow(existingHwnd, SW_RESTORE);
			existingEditor->EnsureVisible();
			SetForegroundWindow(existingHwnd);
			return true;
		}

		auto window = std::make_shared<graphics::VstEditorWindow>();
		const auto hInstance = GetModuleHandle(nullptr);
		if (!window->Create(hInstance, ownedPlugin))
			return false;

		bool cancelled = false;
		{
			std::scoped_lock lock(_vstEditorWindowsMutex);
			cancelled = std::find(_cancelledEditorOpens.begin(), _cancelledEditorOpens.end(), ownedPlugin.get()) != _cancelledEditorOpens.end();
			for (const auto& existingWindow : _vstEditorWindows)
				if (existingWindow && existingWindow->IsOpen() && existingWindow->Plugin().get() == ownedPlugin.get())
				{
					existingHwnd = existingWindow->EditorHwnd();
					break;
				}
			if (!existingHwnd && !cancelled) _vstEditorWindows.push_back(std::move(window));
		}
		if (cancelled)
		{
			window->Destroy();
			return false;
		}
		if (existingHwnd)
		{
			window->Destroy();
			if (IsIconic(existingHwnd)) ShowWindow(existingHwnd, SW_RESTORE);
			SetForegroundWindow(existingHwnd);
		}
		return true;
	}

	bool VstEditorWindowManager::IsVstEditorOpen(const std::shared_ptr<IVstPlugin>& plugin) const
	{
		if (!plugin) return false;
		std::scoped_lock lock(_vstEditorWindowsMutex);
		return std::any_of(_vstEditorWindows.begin(), _vstEditorWindows.end(), [&](const auto& window) {
			return window && window->Plugin().get() == plugin.get() && window->IsOpen();
		});
	}

	bool VstEditorWindowManager::CloseVstEditorForPlugin(const std::shared_ptr<IVstPlugin>& plugin)
	{
		if (!plugin) return false;
		const auto closed = _CloseEditorsIf([&](const IVstPlugin* candidate) { return candidate == plugin.get(); });
		PruneClosedVstEditorWindows();
		return closed;
	}

	bool VstEditorWindowManager::_CloseEditorsIf(const std::function<bool(const IVstPlugin*)>& matches)
	{
		std::vector<std::shared_ptr<graphics::VstEditorWindow>> closing;
		bool cancelled = false;
		{
			std::scoped_lock lock(_vstEditorWindowsMutex);
			for (const auto* plugin : _pendingEditorOpens)
				if (plugin && matches(plugin))
				{
					_cancelledEditorOpens.push_back(plugin);
					cancelled = true;
				}
			for (auto& window : _vstEditorWindows)
			{
				const auto* plugin = window ? window->Plugin().get() : nullptr;
				if (plugin && matches(plugin))
				{
					_closingEditorWindows.push_back(window);
					closing.push_back(std::move(window));
				}
			}
			std::erase_if(_vstEditorWindows, [](const auto& window) { return !window; });
		}
		// DestroyWindow/plugin close can reenter Scene focus handling synchronously.
		for (const auto& window : closing) window->Destroy();
		return cancelled || !closing.empty();
	}

	bool VstEditorWindowManager::ToggleVstEditorForPlugin(const std::shared_ptr<IVstPlugin>& plugin)
	{
		return IsVstEditorOpen(plugin) ? CloseVstEditorForPlugin(plugin) : OpenVstEditorForPlugin(plugin);
	}

	bool VstEditorWindowManager::_TryOpenVstEditorForTakeLoops(const LoopTake& take)
	{
		for (const auto& loop : take.GetLoops())
			if (loop && OpenVstEditorForPlugin(loop->GetVstPlugin(0u))) return true;
		return false;
	}

	bool VstEditorWindowManager::_TryOpenVstEditorForStation(const std::shared_ptr<Station>& station)
	{
		if (!station || station->IsRemote()) return false;

		const auto stationPlugin = station->GetVstPlugin(0u);
		if (stationPlugin && stationPlugin->IsLoaded())
			return OpenVstEditorForPlugin(stationPlugin);

		for (const auto& take : station->GetLoopTakes())
			if (_TryOpenVstEditorForTakeLoops(*take)) return true;
		return false;
	}

	bool VstEditorWindowManager::_TryOpenVstEditorForHover(const std::shared_ptr<base::GuiElement>& hovering)
	{
		for (auto current = hovering; current; current = current->Parent())
		{
			if (const auto loop = std::dynamic_pointer_cast<Loop>(current))
			{
				if (OpenVstEditorForPlugin(loop->GetVstPlugin(0u))) return true;
			}
			else if (const auto take = std::dynamic_pointer_cast<LoopTake>(current))
			{
				if (_TryOpenVstEditorForTakeLoops(*take)) return true;
			}
			else if (const auto station = std::dynamic_pointer_cast<Station>(current))
			{
				if (_TryOpenVstEditorForStation(station)) return true;
			}
		}
		return false;
	}

	bool VstEditorWindowManager::_TakeOwnsPlugin(const LoopTake& take, const IVstPlugin* plugin)
	{
		if (take.OwnsPlugin(plugin)) return true;
		for (const auto& loop : take.GetLoops())
			if (loop->OwnsPlugin(plugin)) return true;
		return false;
	}

	void VstEditorWindowManager::CloseVstEditorsForStation(const std::shared_ptr<Station>& station)
	{
		if (!station) return;
		std::optional<std::vector<std::shared_ptr<LoopTake>>> takes;
		_CloseEditorsIf([&](const IVstPlugin* plugin) {
			if (station->OwnsPlugin(plugin)) return true;
			if (!takes) takes = station->GetLoopTakeSnapshot();
			for (const auto& take : *takes)
				if (_TakeOwnsPlugin(*take, plugin)) return true;
			return false;
		});
	}

	void VstEditorWindowManager::CloseVstEditorsForTake(const std::shared_ptr<LoopTake>& take)
	{
		if (take) _CloseEditorsIf([&](const IVstPlugin* plugin) { return _TakeOwnsPlugin(*take, plugin); });
	}
}
