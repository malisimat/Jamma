///////////////////////////////////////////////////////////
//
// Copyright(c) 2018-2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#pragma once

#include <string>
#include <windows.h>
#include <shlobj.h>
#include <filesystem>

namespace utils
{
	enum PathType
	{
		PATH_ROAMING,
		PATH_MUSIC
	};

	std::wstring GetPath(PathType pathType);
	std::wstring GetParentDirectory(std::wstring dir);
	// Keeps an absolute drive or UNC path usable even when a child crosses MAX_PATH.
	std::wstring ToVerbatimPath(const std::wstring& path);
	// Relative/invalid/unavailable directories leave the dialog's normal location intact.
	bool IsUsableDialogDirectory(const std::wstring& directory);
	// Shows a native folder-picker dialog.
	// Returns the chosen path, or an empty wstring if the user cancelled.
	std::wstring PickDirectory(const std::wstring& title = L"Choose export directory", const std::wstring& initialDirectory = L"");
	// Shows a native file-picker dialog for VST plugins.
	// Opening a .vst3 folder selects its outer bundle; files retain normal behavior.
	// Returns the chosen plugin path, or an empty wstring if the user cancelled.
	std::wstring PickFile(const std::wstring& title = L"Choose VST plugin", HWND owner = nullptr);
	std::wstring PickMediaFile(const std::wstring& title, bool midi, HWND owner);
	// Shows a native file-picker restricted to Jamma session manifests.
	std::wstring PickJamFile(const std::wstring& title = L"Load JAM session");
}
