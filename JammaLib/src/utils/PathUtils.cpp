///////////////////////////////////////////////////////////
//
// Copyright(c) 2018-2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#include <windows.h>
#include <shobjidl_core.h>
#include <wrl/client.h>
#include <memory>
#include <span>
#include <vector>
#include "PathUtils.h"
#include "VstFileDialogEvents.h"

namespace utils
{
	using Microsoft::WRL::ComPtr;

	class FilePicker final
	{
	public:
		FilePicker(const std::wstring& title, DWORD requiredOptions,
			std::span<const COMDLG_FILTERSPEC> filters = {}) noexcept
		{
			// If the caller already uses another apartment model, keep that apartment.
			if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
				IID_PPV_ARGS(&_dialog))))
				return;

			DWORD options = 0;
			_dialog->GetOptions(&options);
			_dialog->SetOptions(options | requiredOptions);
			_dialog->SetTitle(title.c_str());
			if (!filters.empty())
			{
				_dialog->SetFileTypes(static_cast<UINT>(filters.size()), filters.data());
				_dialog->SetFileTypeIndex(1);
			}
		}

		FilePicker(const FilePicker&) = delete;
		FilePicker& operator=(const FilePicker&) = delete;

		~FilePicker()
		{
			_dialog.Reset();
			if (_initialized) CoUninitialize();
		}

		IFileOpenDialog* Get() const noexcept { return _dialog.Get(); }

		std::wstring SelectedPath() const
		{
			ComPtr<IShellItem> item;
			if (FAILED(_dialog->GetResult(&item)) || !item) return {};

			PWSTR path = nullptr;
			const auto status = item->GetDisplayName(SIGDN_FILESYSPATH, &path);
			const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(path, CoTaskMemFree);
			return SUCCEEDED(status) && owned ? std::wstring(owned.get()) : std::wstring{};
		}

	private:
		const bool _initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE));
		ComPtr<IFileOpenDialog> _dialog;
	};
}

std::wstring utils::GetPath(PathType pathType)
{
	if (pathType != PATH_MUSIC && pathType != PATH_ROAMING) return {};
	const auto& folder = pathType == PATH_MUSIC ? FOLDERID_Music : FOLDERID_RoamingAppData;
	PWSTR path = nullptr;
	const auto hr = SHGetKnownFolderPath(folder, KF_FLAG_CREATE, nullptr, &path);
	const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(path, CoTaskMemFree);
	return SUCCEEDED(hr) && owned ? std::wstring(owned.get()) : std::wstring();
}

std::wstring utils::GetParentDirectory(std::wstring dir)
{
	std::filesystem::path p(dir);
	return p.parent_path();
}

std::wstring utils::ToVerbatimPath(const std::wstring& path)
{
	if (path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\")
		|| path.find(L'\0') != std::wstring::npos || !std::filesystem::path(path).is_absolute())
		return path;
	const auto length = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
	if (!length) return path;
	std::vector<wchar_t> buffer(length);
	const auto size = GetFullPathNameW(path.c_str(), length, buffer.data(), nullptr);
	if (!size || size >= length) return path;
	const std::wstring fullPath(buffer.data(), size);
	if (fullPath.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + fullPath.substr(2);
	return L"\\\\?\\" + fullPath;
}

bool utils::IsUsableDialogDirectory(const std::wstring& directory)
{
	if (directory.empty() || directory.find(L'\0') != std::wstring::npos) return false;
	const std::filesystem::path candidate(directory);
	if (!candidate.is_absolute()) return false;
	std::error_code error;
	return std::filesystem::is_directory(candidate, error) && !error;
}

std::wstring utils::PickDirectory(const std::wstring& title, const std::wstring& initialDirectory)
{
	FilePicker picker(title, FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
	const auto dialog = picker.Get();
	if (!dialog) return {};

	if (IsUsableDialogDirectory(initialDirectory))
	{
		// A folder can disappear after validation. A shell failure leaves the default location in place.
		ComPtr<IShellItem> folder;
		if (SUCCEEDED(SHCreateItemFromParsingName(initialDirectory.c_str(), nullptr, IID_PPV_ARGS(&folder))))
			dialog->SetFolder(folder.Get());
	}

	return SUCCEEDED(dialog->Show(nullptr)) ? picker.SelectedPath() : std::wstring{};
}

std::wstring utils::PickFile(const std::wstring& title, HWND owner)
{
	const COMDLG_FILTERSPEC filters[] =
	{
		{ L"VST plugins (*.vst3;*.dll)", L"*.vst3;*.dll" },
		{ L"VST3 plugins (*.vst3)", L"*.vst3" },
		{ L"DLL files (*.dll)", L"*.dll" },
		{ L"All files (*.*)", L"*.*" }
	};

	FilePicker picker(title, FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST, filters);
	const auto dialog = picker.Get();
	if (!dialog) return {};

	auto events = Microsoft::WRL::Make<VstFileDialogEvents>();
	DWORD cookie = 0;
	const bool advised = events && SUCCEEDED(dialog->Advise(events.Get(), &cookie));
	if (!advised)
		std::cerr << "[WARNING][VST picker] bundle selection unavailable; direct files remain selectable" << std::endl;
	ComPtr<IFileDialogCustomize> customize;
	if (advised && SUCCEEDED(dialog->QueryInterface(IID_PPV_ARGS(&customize))))
		customize->AddText(100, L"Open a plugin file, or double-click a .vst3 folder to select its bundle.");

	const auto shown = dialog->Show(owner);
	if (advised) dialog->Unadvise(cookie);
	if (FAILED(shown)) return {};

	// Close(S_OK) from a folder event has no GetResult; the event owns that path.
	if (advised && !events->SelectedBundle().empty()) return events->SelectedBundle();
	return picker.SelectedPath();
}

std::wstring utils::PickJamFile(const std::wstring& title)
{
	const COMDLG_FILTERSPEC filters[] =
	{
		{ L"Jamma sessions (*.jam)", L"*.jam" },
		{ L"All files (*.*)", L"*.*" }
	};

	FilePicker picker(title, FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST, filters);
	const auto dialog = picker.Get();
	if (!dialog) return {};

	dialog->SetDefaultExtension(L"jam");
	return SUCCEEDED(dialog->Show(nullptr)) ? picker.SelectedPath() : std::wstring{};
}

std::wstring utils::PickMediaFile(const std::wstring& title, bool midi, HWND owner)
{
	const COMDLG_FILTERSPEC filters[] = {
		midi ? COMDLG_FILTERSPEC{L"Jamma MIDI (*.jammidi)", L"*.jammidi"}
			: COMDLG_FILTERSPEC{L"WAV audio (*.wav)", L"*.wav"},
		{L"All files (*.*)", L"*.*"}
	};
	FilePicker picker(title, FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST, filters);
	const auto dialog = picker.Get();
	return dialog && SUCCEEDED(dialog->Show(owner)) ? picker.SelectedPath() : std::wstring{};
}
