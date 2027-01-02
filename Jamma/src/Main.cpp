///////////////////////////////////////////////////////////
//
// Copyright(c) 2018-2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#include "NetworkSession.h"
#include "ConsoleWindow.h"
#include "../../console/GlobalKeyGate.h"
#include "../../console/CommandMailbox.h"
#include "../../console/CommandParsing.h"
#include "../../console/Help.h"
#include "../../console/LineRing.h"
#include "Main.h"
#include "../Resource.h"
#include "RigDefaultSave.h"
#include "Window.h"
#include "../../JammaLib/src/graphics/VstEditorWindow.h"
#include "PathUtils.h"
#include "../ninjam/NinjamSession.h"
#include "../io/TextReadWriter.h"
#include "../io/InitFile.h"
#include "../io/IoSessionLoader.h"
#include "../io/StartupConfig.h"
#include "ConsoleCapture.h"
#include "CrtCapture.h"
#include "StartupLog.h"
#include "StartupArguments.h"
#include "JobFailureNotice.h"
#include "../vst/Vst3Plugin.h"
#include <objbase.h>
#include <dbt.h>
#include <shellapi.h>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cctype>
#include <iostream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#include <fstream>
#include <functional>
#include <future>
#include <condition_variable>
#include <list>
#include <stop_token>
#include <filesystem>
#include <sstream>
#include <string_view>

using namespace engine;
using namespace base;
using namespace resources;
using namespace graphics;
using namespace utils;

// ---------------------------------------------------------------------------
// Known public NINJAM servers
// ---------------------------------------------------------------------------
static void PrintNinjamServers()
{
	auto servers = ninjam::NinjamSession::GetReachablePublicServers();
	std::ostringstream output;
	output << "[NINJAM] Commands:\n"
	          << "[NINJAM]   /ninjam  /n          List/refresh public servers\n"
	          << "[NINJAM]   /  /?  /help         General help and controls (offline)\n"
	          << "[NINJAM]   /c <n>  /connect <n> Connect to server by number\n"
	          << "[NINJAM]   /d /q /quit /exit /disconnect  Disconnect\n"
	          << "[NINJAM] Servers:\n";
	for (std::size_t i = 0; i < servers.size(); ++i)
	{
		output << "[NINJAM]   " << (i + 1) << ". "
		          << servers[i].Host
		          << ninjam::NinjamSession::FormatPublicServerSummary(servers[i])
		          << "\n";
	}
	const auto text = output.str();
	std::cout << text << std::flush;
}

static void WriteConsoleEventLine(std::string line)
{
	std::cout << line << std::endl;
}

// Returns true when the message was a slash command (consumed; should NOT
// be forwarded as chat). Returns false for ordinary chat text.
static bool HandleSlashCommand(const std::string& msg, Scene* scene)
{
	const auto parsed = console::ParseCommand(msg);
	if (parsed.Kind == console::CommandKind::Chat) return false;

	if (console::TryWriteGeneralHelp(parsed, std::cout))
	{
		std::cout << std::flush;
		return true;
	}

	if (parsed.Kind == console::CommandKind::Ninjam)
	{
		const auto snapshot = ninjam::NinjamSession::GetPublicServerDirectorySnapshot();
		const bool refreshStarted = ninjam::NinjamSession::RefreshPublicServerDirectoryAsync(
			PrintNinjamServers,
			[] { console::ConsoleCapture::EnableForCurrentThread(true); },
			[] { WriteConsoleEventLine("[NINJAM] Refreshing live metadata from autosong.ninjam.com..."); });
		if (!refreshStarted && (snapshot.RefreshInFlight || !snapshot.HasLiveData))
		{
			WriteConsoleEventLine("[NINJAM] Refreshing live metadata from autosong.ninjam.com...");
		}
		else if (!refreshStarted)
		{
			PrintNinjamServers();
		}
		return true;
	}

	if (parsed.Kind == console::CommandKind::Connect)
	{
		if (parsed.Arguments.empty())
		{
			WriteConsoleEventLine("[NINJAM] Usage: /c <number> or /connect <number>  (type /ninjam or /n for list)");
			return true;
		}
		const int idx = parsed.ServerNumber;

		auto snapshot = ninjam::NinjamSession::GetPublicServerDirectorySnapshot();
		auto servers = ninjam::NinjamSession::GetReachablePublicServers();
		const auto serverCount = static_cast<int>(servers.size());

		if (serverCount == 0)
		{
			WriteConsoleEventLine("[NINJAM] No reachable servers in the current list  (type /ninjam or /n to refresh)");
			return true;
		}

		if (idx < 1 || idx > serverCount)
		{
			WriteConsoleEventLine("[NINJAM] Server number must be 1-"
				+ std::to_string(serverCount) + "  (type /ninjam or /n for list)");
			return true;
		}
		if (scene)
		{
			ninjam::NinjamTempoJoinOptions options;
			options.PushLocalTempoOnJoin = true;
			options.PromptBeforeApplyingRemoteTempo = true;
			scene->ConnectNinjam(servers[idx - 1].Host, options);
		}
		else
			WriteConsoleEventLine("[NINJAM] Not ready yet");
		return true;
	}

	if (parsed.Kind == console::CommandKind::Disconnect)
	{
		if (scene)
			scene->DisconnectNinjam();
		else
			WriteConsoleEventLine("[NINJAM] Not connected");
		return true;
	}

	WriteConsoleEventLine("[CONSOLE] Unknown command /" + parsed.Verb
		+ "  (type / or /help for controls; /ninjam or /n for servers)");
	return true;
}
using namespace io;

#define MAX_JSON_CHARS 1000000u

static std::optional<std::wstring> ReadEnvironmentVariable(const wchar_t* name)
{
	const auto required = GetEnvironmentVariableW(name, nullptr, 0);
	if (required == 0)
		return std::nullopt;

	std::wstring value(required - 1, L'\0');
	GetEnvironmentVariableW(name, value.data(), required);
	return value;
}

static std::wstring DefaultIniPath()
{
	return GetPath(PATH_ROAMING) + L"\\Jamma\\defaults.json";
}

static std::wstring ResolveIniPath()
{
	if (auto initPath = ReadEnvironmentVariable(L"JAMMA_DEFAULTS_PATH"); initPath.has_value() && !initPath->empty())
	{
		std::error_code error;
		const auto absolute = std::filesystem::absolute(*initPath, error);
		return error ? *initPath : absolute.wstring();
	}

	return DefaultIniPath();
}

static bool IsWindowPlacementVisible(const utils::Position2d& position, const utils::Size2d& size)
{
	RECT rect{
		static_cast<LONG>(position.X),
		static_cast<LONG>(position.Y),
		static_cast<LONG>(position.X + static_cast<int>(size.Width)),
		static_cast<LONG>(position.Y + static_cast<int>(size.Height))
	};

	RECT workArea{};
	if (!Window::GetMonitorWorkAreaForRect(rect, workArea))
		return true;

	return rect.right > workArea.left
		&& rect.bottom > workArea.top
		&& rect.left < workArea.right
		&& rect.top < workArea.bottom;
}

static bool UpdateIni(const std::wstring& finalPath, const std::string& data)
{
	return io::TextReadWriter::WriteAtomically(finalPath, data, io::TextReadWriter::PublishMode::ReplaceExisting);
}

static bool SaveRigAtomic(const std::wstring& finalPath, const io::RigFile& rig)
{
	std::stringstream json;
	const auto normalized = io::RigFile::Normalize(rig);
	if (!normalized || !io::RigFile::ToJsonStream(*normalized, json))
		return false;
	// Validate the exact bytes before opening the staging file. A malformed
	// candidate must never replace a curated rig, including invalid UTF-8.
	const auto data = json.str();
	const auto parsed = io::RigFile::FromStream(std::stringstream(data));
	if (!parsed || *parsed != *normalized) return false;
	return io::TextReadWriter::WriteAtomically(finalPath, data, io::TextReadWriter::PublishMode::ReplaceExisting);
}

std::optional<io::InitFile> LoadIni(const std::wstring& initPath)
{
	return InitFile::Read(initPath);
}

std::optional<io::JamFile> LoadJamFile(const std::wstring& path, bool* readable = nullptr)
{
	if (readable) *readable = false;
	if (path.empty()) return std::nullopt;
	io::TextReadWriter reader;
	auto contents = reader.Read(utils::ToVerbatimPath(path), MAX_JSON_CHARS);
	if (readable) *readable = contents.has_value();
	if (!contents.has_value())
	{
		std::cerr << "[LOAD] Could not read JAM: " << EncodeUtf8(path) << std::endl;
		return std::nullopt;
	}

	auto [json, numChars, unused] = std::move(contents.value());
	std::stringstream stream(std::move(json));
	auto parsed = JamFile::FromStream(std::move(stream));
	if (!parsed.has_value())
		std::cerr << "[LOAD] JAM is unreadable: " << EncodeUtf8(path) << std::endl;
	else
		std::cout << "[LOAD] Parsed JAM '" << parsed->Name << "' from " << EncodeUtf8(path)
			<< " with " << parsed->Stations.size() << " station descriptor(s)." << std::endl;
	return parsed;
}

class InteractiveLoadDialogs
{
public:
	struct LoadCancelled {};
	enum Choice : unsigned int { Cancel, SaveFirst, LoadAnyway, Locate, Skip, UseModule, OtherOptions };
	using Prompt = std::function<Choice(std::string, std::string, std::vector<gui::GuiPopupAction>)>;

	static std::optional<std::wstring> Resolve(Window& window, const io::IoSessionLoader::AssetIssue& issue,
		const Prompt& prompt)
	{
		using Kind = io::IoSessionLoader::AssetKind;
		const auto message = issue.Reason + "\n\nSaved asset: " + issue.Name + "\nUsed by: " + issue.Owner;
		const auto owner = window.GetWindowHandle();
		std::wstring module;
		while (!window.CloseRequested())
		{
			if (!module.empty())
			{
				const auto choice = prompt("Use this VST for the saved slot?",
					"Jamma cannot verify the plugin identity. The selected plugin will receive the saved state, "
					"routing and automation.\n\nReplacement: " + utils::EncodeUtf8(module) + "\n\n" + message,
					{{"Use VST", UseModule}, {"Other Options", OtherOptions}});
				if (choice == UseModule) return module;
				if (choice != OtherOptions) break;
			}
			const auto choice = prompt("Session asset unavailable", message,
				{{"Locate", Locate}, {"Skip", Skip}, {"Cancel Load", Cancel}});
			if (choice == Skip) return {};
			if (choice != Locate || window.CloseRequested()) break;
			auto path = issue.Kind == Kind::Vst ? utils::PickFile(L"Locate saved VST plugin", owner)
				: utils::PickMediaFile(L"Locate saved media", issue.Kind == Kind::Midi, owner);
			module.clear();
			if (path.empty() || window.CloseRequested()) continue;
			if (issue.Kind != Kind::Vst) return utils::ToVerbatimPath(path);
			module = std::move(path);
		}
		throw LoadCancelled{};
	}

	struct Exchange
	{
		std::mutex Mutex;
		std::condition_variable_any Ready;
		std::optional<io::IoSessionLoader::AssetIssue> Issue;
		std::optional<std::wstring> Answer;
		bool Answered = false;

		std::optional<std::wstring> Ask(const io::IoSessionLoader::AssetIssue& request, std::stop_token stop)
		{
			std::unique_lock lock(Mutex);
			if (stop.stop_requested()) return {};
			Issue = request;
			Answered = false;
			if (!Ready.wait(lock, stop, [this] { return Answered; })) return {};
			return std::move(Answer);
		}

		void Pump(Window& window, std::stop_source& cancellation, const Prompt& prompt)
		{
			std::optional<io::IoSessionLoader::AssetIssue> request;
			{
				std::scoped_lock lock(Mutex);
				request = std::exchange(Issue, {});
			}
			if (!request) return;
			std::optional<std::wstring> answer;
			try { answer = Resolve(window, *request, prompt); }
			catch (const LoadCancelled&) { cancellation.request_stop(); return; }
			{
				std::scoped_lock lock(Mutex);
				Answer = std::move(answer);
				Answered = true;
			}
			Ready.notify_all();
		}
	};
};

io::JamFile EmptyJam()
{
	std::stringstream stream(JamFile::DefaultJson);
	auto parsed = JamFile::FromStream(std::move(stream));
	if (!parsed.has_value())
		throw std::runtime_error("Built-in empty JAM manifest is invalid");

	auto jam = std::move(parsed.value());
	jam.Name = "empty";
	jam.Ninjam.reset();
	jam.AbsoluteSamplePos = 0u;
	jam.GlobalPhaseOffsetSamps = 0;
	jam.TransportOffsetLoopFrac = 0.0;
	for (auto& station : jam.Stations)
	{
		station.LoopTakes.clear();
		station.VstChain.clear();
		station.StationPhaseOffsetSamps = 0;
	}
	return jam;
}

static const char* MidiStatusText(midi::MidiConnectionStatus status) noexcept
{
	switch (status)
	{
	case midi::MidiConnectionStatus::Disabled: return "disabled";
	case midi::MidiConnectionStatus::Missing: return "missing";
	case midi::MidiConnectionStatus::Ambiguous: return "ambiguous";
	case midi::MidiConnectionStatus::Failed: return "failed";
	case midi::MidiConnectionStatus::Connected: return "connected";
	case midi::MidiConnectionStatus::CapacityExceeded: return "capacity-exceeded";
	}
	return "unknown";
}

static io::JamFile RecoveryJam(const io::RigFile& rig, bool selectedRig)
{
	auto jam = EmptyJam();
	jam.Name = "First-run jam";
	if (!selectedRig) return jam;
	const auto stationTemplate = jam.Stations.front();
	jam.Stations.clear();
	for (const auto& trigger : rig.Triggers)
	{
		if (!trigger.StationTarget || trigger.StationTarget->empty()) continue;
		const auto duplicate = std::any_of(jam.Stations.begin(), jam.Stations.end(),
			[&](const auto& station) { return station.Name == *trigger.StationTarget; });
		if (!duplicate)
		{
			if (jam.Stations.size() >= io::JamFile::MaxStations) break;
			auto station = stationTemplate;
			station.Name = *trigger.StationTarget;
			jam.Stations.push_back(std::move(station));
		}
	}
	if (jam.Stations.empty()) jam.Stations.push_back(stationTemplate);
	return jam;
}

std::optional<io::RigFile> LoadRig(io::InitFile& ini, bool& readable)
{
	io::TextReadWriter txtFile;

	if (ini.Rig.empty())
	{
		readable = false;
		return std::nullopt;
	}
	auto res = txtFile.Read(ini.Rig, MAX_JSON_CHARS);
	readable = res.has_value();
	if (!res.has_value())
		return std::nullopt;
	auto [rigJson, numChars, unused] = std::move(res.value());

	std::stringstream ss(rigJson);
	RigFile::Diagnostics diagnostics;
	auto parsed = RigFile::FromStream(std::move(ss), &diagnostics);
	for (const auto& diagnostic : diagnostics)
		std::cerr << "[RIG] " << (diagnostic.Level == RigFile::Severity::Error ? "Error: " : "Warning: ")
			<< diagnostic.Path << ": " << diagnostic.Message << std::endl;
	if (parsed.has_value() && !io::StartupConfig::ValidateRig(*parsed))
		parsed.reset();
	return parsed;
}

static std::optional<std::wstring> NewGeneratedPath(const std::wstring& directory,
	const wchar_t* stem, const wchar_t* extension)
{
	std::error_code error;
	std::filesystem::create_directories(directory, error);
	if (error) return std::nullopt;
	for (unsigned int suffix = 0; suffix < 1000u; ++suffix)
	{
		const auto name = std::wstring(stem) + (suffix ? L"-" + std::to_wstring(suffix) : L"") + extension;
		const auto candidate = (std::filesystem::path(directory) / name).wstring();
		if (!std::filesystem::exists(candidate, error) && !error)
			return candidate;
		if (error) return std::nullopt;
	}
	return std::nullopt;
}

static bool PublishNewFile(const std::wstring& path, std::string_view data)
{
	return io::TextReadWriter::WriteAtomically(path, data, io::TextReadWriter::PublishMode::CreateOnly);
}

static bool SaveGeneratedRig(const std::wstring& path, const io::RigFile& rig)
{
	std::stringstream stream;
	if (!io::RigFile::ToJsonStream(rig, stream)) return false;
	const auto data = stream.str();
	const auto parsed = io::RigFile::FromStream(std::stringstream(data));
	return parsed && io::StartupConfig::ValidateRig(*parsed)
		&& PublishNewFile(path, data);
}

static bool SaveGeneratedJam(const std::wstring& path, const io::JamFile& jam)
{
	std::stringstream stream;
	if (!io::JamFile::ToStream(jam, stream)) return false;
	const auto data = stream.str();
	const auto parsed = io::JamFile::FromStream(std::stringstream(data));
	return parsed && io::StartupConfig::ValidateJam(*parsed)
		&& PublishNewFile(path, data);
}

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine, int nCmdShow)
{
	const auto initPath = ResolveIniPath();
	console::StartupLog startupLog(initPath);
	auto consoleLines = std::make_shared<console::LineRing>();
	console::ConsoleCapture capture(*consoleLines, {}, [&](std::string_view line) {
		startupLog.Append(line);
		if (auto failure = startupLog.TakeFailure(); !failure.empty())
		{
			consoleLines->Publish(failure);
			OutputDebugStringA(failure.c_str()); // No recursive stream logging.
		}
	});
	startupLog.Write(console::StartupLog::RunStart(LIB_VERSION));
	console::CrtCapture crtCapture(capture);
	const auto drainBackendDiagnostics = [] {
		if (auto fault = console::DiagnosticThread::TakeBackendError())
		{
			console::DiagnosticThread::StartupScope origin(fault->Startup);
			std::cerr << (fault->Type <= static_cast<int>(RtAudioError::DEBUG_WARNING) ? "[WARNING]" : "[ERROR]")
				<< "[ASIO] backend type=" << fault->Type << " message="
				<< std::string_view(fault->Text.data(), fault->Length) << std::endl;
		}
		if (const auto status = console::DiagnosticThread::ConsumeStartupAudioStatus())
		{
			console::DiagnosticThread::StartupScope origin;
			std::cerr << "[WARNING][ASIO] callback stream status=" << status << " (input overflow/output underflow)" << std::endl;
		}
		if (const auto lost = console::DiagnosticThread::ConsumeBackendDropped())
			std::cerr << "[WARNING][ASIO] backend diagnostics dropped/truncated=" << lost << std::endl;
		if (const auto status = console::DiagnosticThread::ConsumeAudioStatus())
		{
			console::DiagnosticThread::StartupScope origin(false);
			std::cerr << "[WARNING][ASIO] callback stream status=" << status << " (input overflow/output underflow)" << std::endl;
		}
		if (const auto suppressed = console::DiagnosticThread::ConsumeSuppressed())
			std::cerr << "[WARNING][diagnostics] suppressed " << suppressed << " callback stream writes; use bounded subsystem fault events" << std::endl;
	};
	try
	{
	struct DirectoryShutdown
	{
		~DirectoryShutdown() { ninjam::NinjamSession::ShutdownPublicServerDirectory(); }
	} directoryShutdown;
	console::ConsoleCapture::EnableForCurrentThread(true);
	{
		std::wstring executable(32768u, L'\0');
		const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
		if (length && length < executable.size())
		{
			executable.resize(length);
			std::cout << "[BOOT] executable=" << EncodeUtf8(executable) << std::endl;
		}
		const DWORD cwdLength = GetCurrentDirectoryW(0, nullptr);
		if (cwdLength > 0)
		{
			std::wstring cwd(cwdLength, L'\0');
			GetCurrentDirectoryW(cwdLength, cwd.data());
			if (!cwd.empty() && cwd.back() == L'\0')
				cwd.pop_back();
			std::cout << "[BOOT] cwd=" << EncodeUtf8(cwd) << std::endl;
		}
	}
	// Initialize COM as STA matching the Steinberg editorhost pattern.
	// CoInitializeEx (not OleInitialize) is used here so that VSTGUI's own
	// OleInitialize call inside Win32Frame::Win32Frame() receives S_OK (first
	// OLE init on this thread) rather than S_FALSE.  Getting S_OK means VSTGUI
	// owns the OLE reference it acquired and will call OleUninitialize on
	// teardown correctly.  Using OleInitialize here steals that reference and
	// causes S_FALSE, which subtly breaks OLE drag-and-drop setup inside
	// attached().  RegisterDragDrop and DirectComposition still work with
	// CoInitializeEx because the thread is still an STA.
	const HRESULT uiComInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	const bool uiComInitialized = SUCCEEDED(uiComInit);

	// Commands and controls have the same app/UI owner. Scene is resolved only
	// when the main loop executes a command, including after session replacement.
	console::CommandMailbox consoleCommands;
	console::ConsoleWindow consoleWindow(consoleCommands);
	console::GlobalKeyGate globalConsoleKeys;
	NetworkSession socketSession;
	if (!socketSession.IsInitialised())
	{
		startupLog.Write("[NINJAM] Failed to initialise socket library");
		return -1;
	}

	startupLog.Write("[BOOT] defaults=" + EncodeUtf8(initPath) + " support-log=" +
		EncodeUtf8(startupLog.Path()));
	const bool defaultsExisted = GetFileAttributesW(initPath.c_str()) != INVALID_FILE_ATTRIBUTES;
	startupLog.Write(std::string("[BOOT] defaults pre-existing=") + (defaultsExisted ? "yes" : "no"));
	auto defaults = LoadIni(initPath);
	bool defaultsValid = defaults.has_value();
	if (defaultsValid)
		std::cout << "[BOOT] Loaded defaults.json; selecting JAM and RIG independently." << std::endl;
	if (!defaultsValid)
	{
		if (defaultsExisted)
		{
			std::cerr << "[BOOT] Existing defaults.json is invalid or unreadable; preserving it and using in-memory defaults." << std::endl;
		}
		else
			std::cout << "[BOOT] No defaults.json; using in-memory first-run defaults." << std::endl;
		defaults = InitFile::FromStream(std::stringstream(
			InitFile::DefaultJson(EncodeUtf8(utils::GetParentDirectory(initPath)))));
	}
	if (!defaults)
	{
		startupLog.Write("[BOOT] built-in defaults invalid; startup aborted");
		return -1;
	}

	StartupArguments startup;
	std::optional<JamFile> startupJam;
	const auto reportStartupError = [&](const std::wstring& message) {
		startupLog.Write("[BOOT] " + EncodeUtf8(message));
		MessageBoxW(nullptr, message.c_str(), L"Jamma startup", MB_OK | MB_ICONERROR);
	};
	if (lpCmdLine && *lpCmdLine)
	{
		int argumentCount = 0;
		const std::unique_ptr<wchar_t*, decltype(&LocalFree)> arguments(
			CommandLineToArgvW(GetCommandLineW(), &argumentCount), LocalFree);
		const auto parsed = arguments && argumentCount > 1
			? StartupArguments::Parse({arguments.get() + 1, static_cast<size_t>(argumentCount - 1)})
			: std::nullopt;
		if (!parsed)
		{
			reportStartupError(L"Usage: Jamma.exe [--jam <session.jam>] [--rig <setup.rig>]");
			return -1;
		}
		startup = *parsed;
	}
	if (!startup.Jam.empty())
	{
		startupJam = LoadJamFile(startup.Jam);
		if (!startupJam || !io::StartupConfig::ValidateJam(*startupJam))
		{
			reportStartupError(L"Could not load the requested JAM: " + startup.Jam);
			return -1;
		}
	}

	// Keep the session's Save target separate from the persisted startup choices.
	const bool temporaryRig = !startup.Rig.empty();
	auto selectedRig = *defaults;
	if (temporaryRig)
	{
		selectedRig.Rig = startup.Rig;
		selectedRig.RigLoadType = InitFile::LOAD_SPECIFIC;
		selectedRig.RigOrigin = "user";
	}

	SceneParams sceneParams(DrawableParams{ "" },
		MoveableParams{ {0, 0}, {0, 0, 0}, 1.0 },
		SizeableParams{ 1400, 1000 });
	sceneParams.StartupDiagnostics = true;
	sceneParams.OnJobThreadStart = [] {
		console::ConsoleCapture::EnableForCurrentThread(true);
	};
	JamFile jam = EmptyJam();
	RigFile rig = RigFile::FromStream(std::stringstream(RigFile::DefaultJson)).value();
	bool rigGenerated = true;
	bool jamGenerated = true;
	const auto logSelection = [](const char* kind, const std::wstring& path,
		const io::StartupConfig::Decision& decision, const char* fallback) {
		std::cout << "[" << kind << "] ";
		if (decision.UseExisting)
			std::cout << "Loaded selected file: " << EncodeUtf8(path);
		else
		{
			if (path.empty()) std::cout << "No path specified";
			else
			{
				const auto reason = decision.State == io::StartupConfig::FileState::Missing ? "File missing" :
					decision.State == io::StartupConfig::FileState::Unreadable ? "File unreadable" : "File invalid";
				std::cout << reason << ": " << EncodeUtf8(path);
			}
			std::cout << "; " << fallback;
		}
		std::cout << std::endl;
	};

	if (defaults.has_value())
	{
		sceneParams.Position = defaults.value().WinPos;
		sceneParams.Size = defaults.value().WinSize;

		if (!IsWindowPlacementVisible(sceneParams.Position, sceneParams.Size))
			sceneParams.Position = Window::Center(sceneParams.Size);

		if (startupJam)
		{
			jam = std::move(*startupJam);
			jamGenerated = false;
		}
		else try
		{
			const bool jamExists = GetFileAttributesW(utils::ToVerbatimPath(defaults->Jam).c_str()) != INVALID_FILE_ATTRIBUTES;
			bool jamReadable = false;
			auto jamOpt = LoadJamFile(defaults->Jam, &jamReadable);
			if (jamOpt && !io::StartupConfig::ValidateJam(*jamOpt)) jamOpt.reset();
			const auto jamDecision = io::StartupConfig::Decide(
				io::StartupConfig::Classify(jamExists, jamReadable, jamOpt.has_value()), defaults->JamOrigin);
			jamGenerated = jamDecision.Generate;
			logSelection("JAM", defaults->Jam, jamDecision, "starting a fresh session.");
			if (jamOpt.has_value())
				jam = std::move(jamOpt.value());
		}
		catch (const std::exception& error)
		{
			std::cerr << "[BOOT] JAM restore failed; continuing with an empty session: " << error.what() << std::endl;
		}
		catch (...)
		{
			std::cerr << "[BOOT] JAM restore failed with an unknown error; continuing with an empty session." << std::endl;
		}

		const bool rigExists = GetFileAttributesW(utils::ToVerbatimPath(selectedRig.Rig).c_str()) != INVALID_FILE_ATTRIBUTES;
		bool rigReadable = false;
		auto rigOpt = LoadRig(selectedRig, rigReadable);
		if (temporaryRig && !rigOpt)
		{
			reportStartupError(L"Could not load the requested RIG: " + startup.Rig);
			return -1;
		}
		// Unavailable station targets remain in the complete canonical rig.
		// Recovery is reserved for unreadable or invalid definitions, never a
		// different jam or disconnected hardware. Load/close do not save the rig.
		const auto rigDecision = io::StartupConfig::Decide(
			io::StartupConfig::Classify(rigReadable || rigExists, rigReadable, rigOpt.has_value()), selectedRig.RigOrigin);
		rigGenerated = rigDecision.Generate;
		logSelection("RIG", selectedRig.Rig, rigDecision, "generating a default rig from available hardware.");
		if (rigOpt.has_value())
			rig = rigOpt.value();
	}

	const auto asioInventory = audio::AudioDevice::DiscoverAsio();
	const auto midiInventory = midi::MidiDevice::InventoryInputDevices();
	const bool hasConfiguredMidiInput = std::any_of(rig.User.Midi.Devices.begin(), rig.User.Midi.Devices.end(),
		[](const auto& device) { return device.Enabled; });
	if (hasConfiguredMidiInput && !midiInventory.Error.empty())
	{
		const auto failure = "[MIDI] configured input inventory failed: " + midiInventory.Error;
		startupLog.Write(failure);
		std::cout << failure << std::endl;
	}

	std::string generatedStationTarget = rigGenerated && !jamGenerated ? jam.Stations.front().Name : "Station1";
	if (rigGenerated)
	{
		std::vector<std::string> midiNames;
		for (const auto& device : midiInventory.Devices)
			midiNames.push_back(device.Name);
		const audio::AsioDeviceInfo* preferred = nullptr;
		const auto ordered = audio::AudioDevice::OrderedCandidateIds(asioInventory, rig.User.Audio, true);
		for (const auto id : ordered)
			for (const auto& device : asioInventory.Devices)
				if (!preferred && device.Id == id && device.Probed && device.OutputChannels > 0u)
					preferred = &device;
		if (preferred)
		{
			rig.User.Audio.Name = preferred->Name;
			rig.User.Audio.NumChannelsIn = preferred->InputChannels;
			rig.User.Audio.NumChannelsOut = preferred->OutputChannels;
		}
		rig = io::StartupConfig::GeneratedRig(rig, preferred ? preferred->InputChannels : 0u,
			midiNames, generatedStationTarget);
	}

	const auto generatedDirectory = utils::GetParentDirectory(initPath);
	// A temporary Jam may need a rig tailored to its Stations. Leave the saved default rig alone.
	const auto generatedRigPath = rigGenerated && !startupJam ?
		NewGeneratedPath(generatedDirectory, L"default", L".rig") : std::nullopt;

	// UI publishes the selected saved default to lifecycle callers, including
	// the MIDI job owner. Readers retain an immutable target through disk work.
	const auto hardwareDefaults = std::make_shared<std::atomic<std::shared_ptr<const io::InitFile>>>(
		std::make_shared<const io::InitFile>(*defaults));
	const auto saveRig = [hardwareDefaults, temporaryRig](const io::RigFile& candidate) {
		if (temporaryRig) return false;
		const auto target = hardwareDefaults->load(std::memory_order_acquire);
		if (!target) return false;
		auto savedDefaults = *target;
		bool readable = false;
		auto saved = LoadRig(savedDefaults, readable);
		return saved && SaveRigAtomic(target->Rig, RigDefaultSave::WithHardwarePreferences(*saved, candidate));
	};
	if (jamGenerated)
		jam = RecoveryJam(rig, !rigGenerated);
	const auto& selectedJamPath = startupJam ? startup.Jam : defaults->Jam;
	const auto jamDirectory = !selectedJamPath.empty() ?
		utils::GetParentDirectory(selectedJamPath) :
		utils::GetParentDirectory(initPath);
	startupLog.Write("[BOOT] generated-directory=" + EncodeUtf8(generatedDirectory));
	const auto createScene = [&](JamFile source)
		-> std::optional<std::shared_ptr<Scene>>
	{
		try
		{
			return Scene::FromFile(sceneParams, std::move(source), rig, utils::ToVerbatimPath(jamDirectory), saveRig);
		}
		catch (const std::exception& error)
		{
			std::cerr << "[BOOT] Scene creation failed: " << error.what() << std::endl;
		}
		catch (...)
		{
			std::cerr << "[BOOT] Scene creation failed with an unknown error." << std::endl;
		}
		return std::nullopt;
	};

	auto scene = createScene(std::move(jam));

	if (!scene.has_value())
	{
		if (startupJam)
		{
			reportStartupError(L"Could not restore the requested JAM: " + startup.Jam);
			return -1;
		}
		std::cout << "[BOOT] Could not restore JAM; starting with an empty session." << std::endl;
		jamGenerated = true;
		generatedStationTarget = "Station1";
		scene = createScene(RecoveryJam(rig, !rigGenerated));
	}
	if (!scene.has_value())
	{
		startupLog.Write("[BOOT] Failed to create empty Scene; quitting");
		std::cout << "Failed to create empty Scene... quitting" << std::endl;
		return -1;
	}
	if (scene.value()->SnapshotStations().empty())
	{
		std::cerr << "[BOOT] Scene has no constructed Station." << std::endl;
		return -1;
	}

	sceneParams.StartupDiagnostics = false; // Runtime replacement jobs have runtime origin.
	if (defaults.has_value())
		scene.value()->SetLogging(defaults.value().Logging);
	ResourceLib resourceLib;
	Window window(*(scene.value()), resourceLib);

	JobFailureNotice jobFailureNotice;
	const auto reportJobFailure = [&]() noexcept {
		jobFailureNotice.Report(scene.value()->JobThreadFailureDetail(),
			[&](std::string_view detail) { return JobFailureNotice::Show(window.GetWindowHandle(), detail); },
			[&](std::string_view detail) {
				const auto path = JobFailureNotice::FallbackPath(initPath);
				return JobFailureNotice::Persist(path.c_str(), detail);
			},
			JobFailureNotice::Debug);
	};
	const auto releaseSceneAndWindow = [&] {
		window.Release();
		vst::DrainUiThreadDestroyQueue();

		// Join Scene and directory workers before restoring global stream buffers.
		ninjam::NinjamSession::ShutdownPublicServerDirectory();
		scene.reset();
		vst::DrainUiThreadDestroyQueue();

		if (uiComInitialized) CoUninitialize();
		drainBackendDiagnostics();
		crtCapture.Stop();
		capture.Stop();
	};
	if (const auto result = window.Create(hInstance, nCmdShow, IDI_JAMMA, IDI_JAMMA_SMALL); result != 0)
	{
		startupLog.Write("[BOOT] Renderer startup failed. Exiting before starting audio or publishing defaults.");
		consoleCommands.Close();
		scene.value()->Shutdown();
		reportJobFailure();
		releaseSceneAndWindow();
		return result;
	}

	bool globalCapture = scene.value()->InitGlobalKeyCapture();

	scene.value()->Controls().SetMidiInputInventory(midiInventory);
	{
		const auto& requested = rig.User.Audio;
		std::ostringstream detail;
		detail << "[ASIO] requested name='" << requested.Name << "' in=" << requested.NumChannelsIn
			<< " out=" << requested.NumChannelsOut << " rate=" << requested.SampleRate
			<< " buffer=" << requested.BufSize << " buffers=" << requested.NumBuffers;
		startupLog.Write(detail.str());
		if (!asioInventory.EnumerationError.empty())
		{
			const auto failure = "[ASIO] configured audio inventory failed: " + asioInventory.EnumerationError;
			startupLog.Write(failure);
			std::cout << failure << std::endl;
		}
	}
	if (!rigGenerated && !rig.User.Audio.Name.empty())
		for (const auto& device : asioInventory.Devices)
			if (device.Name == rig.User.Audio.Name && !device.ProbeError.empty())
			{
				const auto failure = "[ASIO] selected device '" + device.Name +
					"' could not be probed: " + device.ProbeError;
				startupLog.Write(failure);
				std::cout << failure << std::endl;
				break;
			}
	scene.value()->InitAudio(rigGenerated, &asioInventory);
	const auto& asioReport = scene.value()->GetAsioOpenReport();
	for (const auto& attempt : asioReport.Attempts)
	{
		std::ostringstream detail;
		detail << "[ASIO] attempt device='" << attempt.Name << "' in=" << attempt.InputChannels
			<< " out=" << attempt.OutputChannels << " rate=" << attempt.SampleRate
			<< " buffer=" << attempt.BufferSize << " buffers=" << attempt.NumBuffers
			<< " opened=" << attempt.Opened << " started=" << attempt.Started;
		if (!attempt.Error.empty()) detail << " error=" << attempt.Error;
		startupLog.Write(detail.str());
		std::cout << "[ASIO] Attempt '" << attempt.Name << "' in=" << attempt.InputChannels
			<< " out=" << attempt.OutputChannels << " rate=" << attempt.SampleRate
			<< " buffer=" << attempt.BufferSize << " opened=" << attempt.Opened
			<< " started=" << attempt.Started << " " << attempt.Error << std::endl;
	}
	for (const auto& attempt : scene.value()->Controls().GetMidiConnectionResult().Attempts)
	{
		startupLog.Write("[MIDI] request='" + attempt.RequestedName + "' connected='" +
			attempt.ConnectedName + "' status=" + MidiStatusText(attempt.Status) +
			(attempt.Error.empty() ? "" : " error=" + attempt.Error));
		std::cout << "[MIDI] Request '" << attempt.RequestedName << "' connected='"
			<< attempt.ConnectedName << "' status=" << MidiStatusText(attempt.Status)
			<< " " << attempt.Error << std::endl;
	}
	if (asioReport.StartedParams)
	{
		const auto& actual = *asioReport.StartedParams;
		std::ostringstream detail;
		detail << "[ASIO] started name='" << actual.Name << "' in=" << actual.NumInputChannels
			<< " out=" << actual.NumOutputChannels << " rate=" << actual.SampleRate
			<< " buffer=" << actual.BufSize << " buffers=" << actual.NumBuffers
			<< " latency-in=" << actual.InputLatency << " latency-out=" << actual.OutputLatency;
		startupLog.Write(detail.str());
		if (actual.NumInputChannels == 0u)
			startupLog.Write("[ASIO] warning: no input channels opened; audio recording is unavailable; Trigger input is []");
	}
	else startupLog.Write("[ASIO] no stream started; audio recording and MIDI input are unavailable; empty scene remains usable");
	if (!rigGenerated && asioReport.StartedParams)
	{
		const auto& actual = *asioReport.StartedParams;
		const auto& requested = rig.User.Audio;
		if (requested.Name != actual.Name || requested.NumChannelsIn != actual.NumInputChannels ||
			requested.NumChannelsOut != actual.NumOutputChannels || requested.SampleRate != actual.SampleRate ||
			requested.BufSize != actual.BufSize || requested.NumBuffers != actual.NumBuffers)
			startupLog.Write("[RIG] warning: selected audio request differs from started stream; selected file retained");
	}
	if (!rigGenerated)
	{
		for (const auto& attempt : scene.value()->Controls().GetMidiConnectionResult().Attempts)
			if (attempt.Status != midi::MidiConnectionStatus::Connected &&
				attempt.Status != midi::MidiConnectionStatus::Disabled)
				startupLog.Write("[RIG] warning: selected MIDI request '" + attempt.RequestedName +
					"' status=" + MidiStatusText(attempt.Status) + "; selected file retained");
	}

	bool generatedRigPublished = false;
	if (rigGenerated && asioReport.StartedParams)
	{
		const auto publishGeneratedRig = [&](const io::RigFile& candidate) {
			if (generatedRigPath && !generatedRigPublished)
				generatedRigPublished = SaveGeneratedRig(*generatedRigPath, candidate);
		};
		const auto& actual = *asioReport.StartedParams;
		const auto connection = scene.value()->Controls().GetMidiConnectionResult();
		const auto acceptedBeforeFinalisation = scene.value()->AcceptedRigSnapshot();
		const auto& openedRig = acceptedBeforeFinalisation ? acceptedBeforeFinalisation->Rig : rig;
		auto finalRig = io::StartupConfig::WithOpenedInputs(openedRig, actual.NumInputChannels,
			connection.ConnectedRegistryIds, generatedStationTarget);

		std::stringstream initialStream, finalStream;
		RigFile::ToJsonStream(openedRig, initialStream);
		RigFile::ToJsonStream(finalRig, finalStream);
		if (initialStream.str() == finalStream.str())
			publishGeneratedRig(finalRig);
		else
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
			bool submitted = false;
			while (std::chrono::steady_clock::now() < deadline)
			{
				const auto accepted = scene.value()->AcceptedRigSnapshot();
				if (submitted && accepted)
				{
					std::stringstream acceptedStream;
					RigFile::ToJsonStream(accepted->Rig, acceptedStream);
					if (acceptedStream.str() == finalStream.str()) break;
				}
				if (!submitted)
				{
					const auto result = scene.value()->RequestRigEdit(finalRig);
					if (result == engine::RigCoordinator::EditResult::Pending) submitted = true;
					else if (result != engine::RigCoordinator::EditResult::AudioCallbackInactive &&
						result != engine::RigCoordinator::EditResult::EditsDisabled) break;
				}
				Sleep(10);
			}
		}
		rig = std::move(finalRig);
		const auto accepted = scene.value()->AcceptedRigSnapshot();
		std::stringstream acceptedStream;
		if (accepted) RigFile::ToJsonStream(accepted->Rig, acceptedStream);
		// First-run publication is explicit and independent of runtime transition acceptance.
		if (accepted && acceptedStream.str() == finalStream.str()) publishGeneratedRig(accepted->Rig);
		if (generatedRigPath && generatedRigPublished && acceptedStream.str() == finalStream.str())
		{
			defaults->Rig = *generatedRigPath;
			defaults->RigOrigin = std::string(io::StartupConfig::GeneratedOrigin);
			std::cout << "[RIG] Published " << EncodeUtf8(*generatedRigPath)
				<< " inputs=" << actual.NumInputChannels << " outputs=" << actual.NumOutputChannels
				<< " rate=" << actual.SampleRate << "; Trigger input indices are zero-based." << std::endl;
			startupLog.Write("[RIG] published=" + EncodeUtf8(*generatedRigPath) +
				" target=" + *rig.Triggers.front().StationTarget + " input indices are zero-based");
		}
		else if (startupJam)
			startupLog.Write("[RIG] generated routing for the requested JAM is session-only");
		else
		{
			std::cerr << "[RIG] Final routing was not accepted and published; retaining in-memory startup rig." << std::endl;
			startupLog.Write("[RIG] final routing not accepted or published");
		}
	}
	else if (rigGenerated)
	{
		std::cerr << "[RIG] Audio did not start; generated rig will not be published." << std::endl;
		startupLog.Write("[RIG] no generated rig published because audio did not start");
	}

	bool generatedJamPublished = false;
	if (jamGenerated && !temporaryRig)
	{
		const auto jamPath = NewGeneratedPath(generatedDirectory, L"default", L".jam");
		// Only a selected rig contributes station names to the built-in recovery JAM.
		const auto candidate = RecoveryJam(rig, !rigGenerated);
		if (jamPath && SaveGeneratedJam(*jamPath, candidate))
		{
			generatedJamPublished = true;
			defaults->Jam = *jamPath;
			defaults->JamOrigin = std::string(io::StartupConfig::GeneratedOrigin);
			std::cout << "[JAM] Published " << EncodeUtf8(*jamPath) << std::endl;
			startupLog.Write("[JAM] published=" + EncodeUtf8(*jamPath) +
				" stations=" + std::to_string(candidate.Stations.size()));
		}
		else
		{
			std::cerr << "[JAM] Could not publish generated session." << std::endl;
			startupLog.Write("[JAM] generated session publication failed");
		}
	}
	bool rigReadyForDefaults = (!temporaryRig && !rigGenerated) ||
		(generatedRigPath && defaults->Rig == *generatedRigPath && generatedRigPublished);
	const bool jamReadyForDefaults = !jamGenerated || generatedJamPublished;
	if (temporaryRig)
		startupLog.Write("[BOOT] requested rig is session-only, skipping automatic defaults publication");
	else if (!rigReadyForDefaults)
		startupLog.Write("[BOOT] defaults publication deferred: no validated rig file");
	if (!jamReadyForDefaults)
		startupLog.Write("[BOOT] defaults publication deferred: no validated jam file");
	std::wstring publishedDefaultsPath = initPath;
	if (rigReadyForDefaults && jamReadyForDefaults && defaultsValid && (defaults->RigOrigin == io::StartupConfig::GeneratedOrigin ||
		defaults->JamOrigin == io::StartupConfig::GeneratedOrigin))
	{
		std::stringstream stream;
		if (InitFile::ToStream(*defaults, stream) && UpdateIni(initPath, stream.str()))
			startupLog.Write("[BOOT] defaults published=" + EncodeUtf8(initPath));
		else startupLog.Write("[BOOT] defaults publication failed path=" + EncodeUtf8(initPath));
	}
	else if (rigReadyForDefaults && jamReadyForDefaults && !defaultsExisted)
	{
		std::stringstream stream;
		if (InitFile::ToStream(*defaults, stream) && PublishNewFile(initPath, stream.str()))
			startupLog.Write("[BOOT] defaults published=" + EncodeUtf8(initPath));
		else startupLog.Write("[BOOT] defaults publication failed path=" + EncodeUtf8(initPath));
	}
	else if (rigReadyForDefaults && jamReadyForDefaults && !defaultsValid && defaultsExisted)
	{
		const auto recoveryPath = NewGeneratedPath(generatedDirectory, L"defaults-recovered", L".json");
		std::stringstream stream;
		if (recoveryPath && InitFile::ToStream(*defaults, stream) && PublishNewFile(*recoveryPath, stream.str()))
		{
			publishedDefaultsPath = *recoveryPath;
			startupLog.Write("[BOOT] recovery defaults published=" + EncodeUtf8(*recoveryPath) +
				"; set JAMMA_DEFAULTS_PATH to use it; original retained=" + EncodeUtf8(initPath));
		}
		else startupLog.Write("[BOOT] recovery defaults publication failed; original retained=" + EncodeUtf8(initPath));
	}
	for (const auto& trigger : rig.Triggers)
	{
		std::ostringstream route;
		route << "[RIG] trigger='" << trigger.Name << "' id='" << trigger.Id
			<< "' station='" << (trigger.StationTarget ? *trigger.StationTarget : "none") << "' adc=";
		for (const auto& input : trigger.CaptureInputs.Audio)
			route << input.Channel << "(physical " << input.Channel + 1u << "),";
		route << " loop-midi=";
		for (const auto& name : trigger.CaptureInputs.Midi) route << "'" << name << "',";
		startupLog.Write(route.str());
	}
	std::ostringstream startupSummary;
	startupSummary << "[BOOT] startup summary audio=" << (asioReport.StartedParams ? "started" : "unavailable");
	if (asioReport.StartedParams)
	{
		const auto& actual = *asioReport.StartedParams;
		startupSummary << " asio='" << actual.Name << "' rate=" << actual.SampleRate
			<< " in=" << actual.NumInputChannels << " out=" << actual.NumOutputChannels;
	}
	startupSummary << " midi=";
	for (const auto& device : scene.value()->Controls().GetMidiConnectionResult().Connected)
		startupSummary << "'" << device.Name << "' ";
	startupSummary << " stations=" << scene.value()->SnapshotStations().size()
		<< " triggers=" << rig.Triggers.size()
		<< " rig=" << EncodeUtf8(temporaryRig ? startup.Rig : defaults->Rig)
		<< " jam=" << EncodeUtf8(selectedJamPath)
		<< " defaults=" << EncodeUtf8(publishedDefaultsPath)
		<< " log=" << EncodeUtf8(startupLog.Path());
	startupLog.Write(startupSummary.str());

	if (!jamGenerated && defaults)
	{
		scene.value()->Controls().SetSessionSaveFolder(jamDirectory);
		if (startupJam || defaults->JamOrigin != io::StartupConfig::GeneratedOrigin)
			scene.value()->Controls().SetCurrentJamPath(selectedJamPath);
	}
	const auto configureDefaultJamSave = [&]() {
		scene.value()->SetRuntimeDialogFallback([owner = window.GetWindowHandle()](const std::string& title, const std::string& message) {
			const auto wideTitle = utils::DecodeUtf8(title), wideMessage = utils::DecodeUtf8(message);
			MessageBoxW(owner,wideMessage.c_str(),wideTitle.c_str(),MB_OK | MB_ICONWARNING);
		});
		if (const auto currentDefaults = LoadIni(initPath))
			scene.value()->Controls().SetDefaultJamSaver(currentDefaults->Jam, [initPath](const std::wstring& savedPath)
				-> SessionControls::DefaultJamWriteResult {
			auto current = LoadIni(initPath);
			if (!current) return false;
			current->Jam = savedPath;
			current->JamLoadType = io::InitFile::LOAD_SPECIFIC;
			current->JamOrigin = "user";
			std::stringstream stream;
			if (!io::InitFile::ToStream(*current, stream) || !UpdateIni(initPath, stream.str())) return false;
				return SessionControls::DefaultJamWriteResult{std::move(*current)};
			}, [&](const io::InitFile& updated) {
				*defaults = updated;
				hardwareDefaults->store(std::make_shared<const io::InitFile>(updated), std::memory_order_release);
			});
	};
	configureDefaultJamSave();
	hardwareDefaults->store(std::make_shared<const io::InitFile>(*defaults), std::memory_order_release);
	RigDefaultSave rigDefaultSave(GetPath(PATH_ROAMING) + L"\\Jamma", initPath, SaveRigAtomic, UpdateIni);
	if (const auto accepted = scene.value()->AcceptedRigSnapshot())
		rigDefaultSave.InitializeCurrentPath(selectedRig, !rigGenerated && selectedRig.RigOrigin != io::StartupConfig::GeneratedOrigin, accepted->Revision);
	MSG msg{};
	bool active = true;
	const auto startupDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	bool startupCompletionArmed = false;
	bool startupCaptureFinished = false;
	const auto startupJobsFinished = std::make_shared<std::atomic<bool>>(false);
	struct SessionLoadFiles
	{
		std::wstring Path;
		std::optional<io::JamFile> Jam;
		std::optional<io::IoSessionLoader::PreparedMedia> Media;
	};
	struct SessionLoadCandidate
	{
		std::shared_ptr<Scene> Replacement;
		std::shared_ptr<const RigSnapshot> AcceptedRig;
		io::IoSessionLoader::SkipCounts Skipped;
		io::IoSessionLoader::SkipCounts Recovered;
	};
	struct SessionLoadPreflight
	{
		std::uint64_t Scene = 0;
		std::uint64_t Operation = 0;
		std::stop_source Cancellation;
		std::shared_ptr<InteractiveLoadDialogs::Exchange> Prompts;
		std::future<SessionLoadFiles> Result;
		~SessionLoadPreflight() { Cancellation.request_stop(); }
	};
	std::list<SessionLoadPreflight> loadFiles;
	std::optional<SessionLoadCandidate> loadCandidate;
	const auto discardCandidate = [&] {
		if (!loadCandidate) return;
		loadCandidate->Replacement->Shutdown();
		loadCandidate.reset();
	};
	bool consoleCreationAttempted = false;
	bool pendingConsoleToggle = false;
	bool explicitConsoleAction = false;
	const console::ConsoleWindow::ExecuteCommand executeConsoleCommand = [&](const std::string& text) {
		if (HandleSlashCommand(text, scene.value().get())) return "Command handled";
		return scene.value()->SendNinjamChat(text) ? "Chat sent" : "Chat not sent";
	};
	const auto pumpGlobalKeys = [&] {
		actions::KeyAction globalKeyAction;
		for (unsigned tracked = 0; tracked < console::GlobalKeyGate::KeyCount && scene.value()->PumpGlobalKeyCapture(globalKeyAction); ++tracked)
			if (globalConsoleKeys.Forward(globalKeyAction.KeyChar,
				globalKeyAction.KeyActionType == actions::KeyAction::KEY_DOWN, consoleWindow.Foreground()))
				window.OnAction(globalKeyAction);
	};
	const auto pumpMessages = [&] {
		// Dispatch one message before checking the budget so queued work always progresses.
		constexpr auto messagePumpBudget = std::chrono::milliseconds(2);
		const auto messagePumpStart = std::chrono::steady_clock::now();
		while (!window.CloseRequested() && PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			// PeekMessage can deliver a sent WM_CLOSE before returning a queued message.
			if (window.CloseRequested() && msg.message != WM_QUIT) break;
			if (msg.message == WM_DEVICECHANGE && msg.wParam == DBT_DEVNODES_CHANGED)
			{
				scene.value()->Controls().RequestMidiRefresh();
				scene.value()->Controls().RequestAudioRefresh();
			}
			if (msg.message == WM_QUIT)
			{
				active = false;
				break;
			}

			bool dispatch = true;
			if (msg.message == WM_KEYDOWN || msg.message == WM_KEYUP
				|| msg.message == WM_SYSKEYDOWN || msg.message == WM_SYSKEYUP)
			{
				const bool down = msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN;
				dispatch = !globalCapture || globalConsoleKeys.Observe(static_cast<unsigned>(msg.wParam), down,
					consoleWindow.Contains(msg.hwnd), msg.hwnd == window.GetWindowHandle(),
					(msg.lParam & (1LL << 30)) != 0);
			}
			if (dispatch && (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) && msg.wParam == 'W' &&
				(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_SHIFT) & 0x8000) &&
				!(GetKeyState(VK_RMENU) & 0x8000))
			{
				if (const auto editor = graphics::VstEditorWindow::WireTarget(msg.hwnd))
					if ((msg.lParam & (1LL << 30)) || scene.value()->WiringShortcut((GetKeyState(VK_MENU) & 0x8000) != 0, editor.get()))
						dispatch = false;
			}
			if (dispatch)
			{
				TranslateMessage(&msg);
				DispatchMessage(&msg);
			}
			if (std::chrono::steady_clock::now() - messagePumpStart >= messagePumpBudget)
				break;
		}
	};
	using Dialog = InteractiveLoadDialogs;
	const Dialog::Prompt prompt = [&](std::string title, std::string message, std::vector<gui::GuiPopupAction> actions) {
		const auto decision = scene.value()->ChooseRuntimeDialog(std::move(title), std::move(message), std::move(actions));
		const auto canPresent = [&] { return active && !window.CloseRequested() && !scene.value()->JobThreadFailed(); };
		// VST reconstruction is synchronous on the UI thread. Keep the current
		// Scene drawing and receiving input while its popup owns the decision.
		while (canPresent() && !decision->has_value())
		{
			window.Render();
			if (!canPresent()) break;
			window.Swap();
			if (decision->has_value()) break;
			MsgWaitForMultipleObjectsEx(0, nullptr, 16, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
			pumpMessages();
			if (canPresent()) pumpGlobalKeys();
		}
		if (canPresent()) return static_cast<Dialog::Choice>(decision->value());
		*decision = Dialog::Cancel;
		return Dialog::Cancel;
	};
	while (active && !window.CloseRequested())
	{
		if (scene.value()->JobThreadFailed()) { consoleWindow.RetainOutputForExit(*consoleLines); break; } // UI owns orderly stop and join below.
		pumpMessages();

		if (!active || window.CloseRequested())
			break;
		drainBackendDiagnostics();
		if (!startupCaptureFinished)
		{
			if (startupJobsFinished->load(std::memory_order_acquire))
			{
				capture.CompleteStartup("[BOOT] startup restore and initial jobs complete");
				startupCaptureFinished = true;
			}
			else if (std::chrono::steady_clock::now() >= startupDeadline)
			{
				capture.CompleteStartup("[WARNING][BOOT] startup diagnostic window timed out after 30 seconds; continuous run.log capture remains active");
				startupCaptureFinished = true;
			}
		}
		consoleWindow.PumpFrame(*consoleLines, executeConsoleCommand);
		consoleWindow.UpdateStatus(scene.value()->NinjamConnected());

		pumpGlobalKeys();

		if (window.ConsumeConsoleToggleRequest())
		{
			explicitConsoleAction = true;
			if (consoleCreationAttempted)
			{
				// Retry only for an explicit user action, never once per frame.
				if (!consoleWindow.Created() && !consoleWindow.CreateHidden(hInstance))
					std::cerr << "[CONSOLE] Could not create native command window.\n";
				else consoleWindow.Toggle();
			}
			else pendingConsoleToggle = !pendingConsoleToggle;
		}
		if (scene.value()->ConsumePanelRigLoadRequest())
		{
			wchar_t filename[32768] = L"";
			OPENFILENAMEW dialog{};
			dialog.lStructSize = sizeof(dialog); dialog.hwndOwner = window.GetWindowHandle();
			dialog.lpstrFilter = L"Jamma rig (*.rig)\0*.rig\0\0";
			dialog.lpstrFile = filename; dialog.nMaxFile = static_cast<DWORD>(std::size(filename));
			dialog.lpstrTitle = L"Load rig";
			dialog.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;
			if (GetOpenFileNameW(&dialog))
			{
				auto selected = *defaults; selected.Rig = filename;
				bool readable = false;
				const auto candidate = LoadRig(selected, readable);
				engine::RigCoordinator::EditReceiptPtr receipt;
				using Result = engine::RigCoordinator::EditResult;
				const auto result = candidate ? scene.value()->RequestRigEdit(*candidate, &receipt) : Result::ValidationFailed;
				const auto notice = [&](const std::string& message) { scene.value()->ReportRuntimeNotice("Load rig", message); };
				switch (result)
				{
				case Result::Pending:
					rigDefaultSave.TrackLoadedPath(filename, scene.value()->Identity(), std::move(receipt));
					break;
				case Result::ReinitialisationRequired:
					notice("This rig changes device or startup settings. Launch Jamma with this command to use it once:\nJamma.exe --rig \"" +
						EncodeUtf8(filename) + "\"");
					break;
				case Result::ValidationFailed:
					notice("The rig could not be read or validated. Check the log for details.");
					break;
				case Result::AudioCallbackInactive:
					notice("Start audio before loading a rig, or launch Jamma with --rig.");
					break;
				case Result::TriggerBusy:
					notice("A trigger is busy. Try loading the rig again when it is idle.");
					break;
				default:
					notice("The rig change could not start. Wait for other operations to finish and try again.");
				}
			}
		}
		const bool windowLoadRequested = window.ConsumeJamLoadRequest();
		const bool panelLoadRequested = scene.value()->Controls().ConsumePanelLoadRequest();
		if ((windowLoadRequested || panelLoadRequested) && scene.value()->Controls().BeginLoadDecision())
		{
			const auto choice = prompt("Save the current session before loading?",
				"The current session may contain unsaved changes.",
				{{"Save First", Dialog::SaveFirst}, {"Load Anyway", Dialog::LoadAnyway}, {"Cancel", Dialog::Cancel}});
			using Decision = SessionControls::LoadDecision;
			scene.value()->Controls().FinishLoadDecision(choice == Dialog::SaveFirst ? Decision::SaveFirst :
				choice == Dialog::LoadAnyway ? Decision::LoadAnyway : Decision::Cancel);
		}
		if (!active || window.CloseRequested()) break;
		scene.value()->PumpDeviceAndFileControls();
		if (window.CloseRequested()) break;
		if (scene.value()->Controls().ConsumeSavedLoadContinuation())
			scene.value()->Controls().PickSessionForLoad();
		if (auto path = scene.value()->Controls().TakeSessionLoadPreflightPath(); !path.empty())
		{
			const auto identity = scene.value()->LoadPreflightIdentity();
			try
			{
				const auto accepted = scene.value()->AcceptedRigSnapshot();
				const auto runtimeRate = scene.value()->GetAudioStreamParams().SampleRate;
				const auto rate = runtimeRate ? runtimeRate : accepted ? accepted->Rig.User.Audio.SampleRate : 0u;
				const auto expectedSampleRate = rate ? std::optional{rate} : std::nullopt;
				auto& job = loadFiles.emplace_back();
				job.Scene = scene.value()->Identity();
				job.Operation = identity.value();
				job.Prompts = std::make_shared<InteractiveLoadDialogs::Exchange>();
				job.Result = std::async(std::launch::async,
					[path = std::move(path), stop = job.Cancellation.get_token(), prompts = job.Prompts, expectedSampleRate] {
					SessionLoadFiles files;
					files.Path = path;
					if (stop.stop_requested()) return files;
					files.Jam = LoadJamFile(path);
					if (files.Jam && !stop.stop_requested())
					{
						// Leave headroom for the live scene, incoming Loop buffers and plugins.
						MEMORYSTATUSEX memory{sizeof(memory)};
						const auto budget = GlobalMemoryStatusEx(&memory)
							? (std::min)({memory.ullAvailPhys, memory.ullAvailPageFile, memory.ullAvailVirtual}) / 2
							: io::IoSessionLoader::DefaultPreparedMediaBudget;
						files.Media.emplace(io::IoSessionLoader::PrepareMedia(*files.Jam, utils::ToVerbatimPath(utils::GetParentDirectory(path)),
							stop, [&](const auto& issue) { return prompts->Ask(issue, stop); }, expectedSampleRate, budget));
					}
					return files;
				});
			}
			catch (const std::exception& error)
			{
				if (!loadFiles.empty() && !loadFiles.back().Result.valid()) loadFiles.pop_back();
				scene.value()->FinishSessionLoad(false, "Could not start session preflight: " + std::string(error.what()));
			}
		}
		for (auto it = loadFiles.begin(); it != loadFiles.end();)
		{
			const bool current = it->Scene == scene.value()->Identity() &&
				scene.value()->LoadPreflightIdentity() == it->Operation;
			if (!current) it->Cancellation.request_stop();
			else it->Prompts->Pump(window, it->Cancellation, prompt);
			if (!active || window.CloseRequested()) break;
			if (it->Result.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) { ++it; continue; }
			const bool cancelled = it->Cancellation.stop_requested();
			auto completion = std::move(it->Result);
			it = loadFiles.erase(it);
			if (!current) continue;
			if (cancelled)
			{
				scene.value()->FinishSessionLoad(false, "Load cancelled");
				continue;
			}
			std::shared_ptr<Scene> replacement;
			try
			{
				auto files = completion.get();
				if (!files.Jam || !files.Media) throw std::runtime_error("The JAM could not be read");
				if (window.CloseRequested()) break;
				const auto accepted = scene.value()->AcceptedRigSnapshot();
				if (!accepted) throw std::runtime_error("The live rig is unavailable");
				io::IoSessionLoader::SkipCounts skipped{};
				io::IoSessionLoader::SkipCounts recovered{};
				auto loaded = Scene::FromFile(sceneParams, std::move(*files.Jam), accepted->Rig,
					utils::GetParentDirectory(files.Path), saveRig, &*files.Media, &skipped,
					[&](const auto& issue) { return Dialog::Resolve(window, issue, prompt); },
					&recovered, scene.value()->GetAudioStreamParams());
				if (!loaded) throw std::runtime_error("The session could not be reconstructed");
				replacement = std::move(*loaded);
				if (!window.CloseRequested() && scene.value()->AdmitPreparedSessionLoad(std::move(files.Path), accepted))
					loadCandidate.emplace(SessionLoadCandidate{std::move(replacement), accepted, skipped, recovered});
			}
			catch (const InteractiveLoadDialogs::LoadCancelled&)
			{ scene.value()->FinishSessionLoad(false, "Load cancelled"); }
			catch (const std::exception& error)
			{ scene.value()->FinishSessionLoad(false, "Load failed; current session retained: " + std::string(error.what())); }
			catch (...) { scene.value()->FinishSessionLoad(false, "Load failed; current session retained"); }
			if (replacement) replacement->Shutdown();
		}
		if (!active || window.CloseRequested()) break;
		const auto pendingJamPath = scene.value()->Controls().TakeReadySessionLoad();
		if (!pendingJamPath.empty())
		{
			if (window.CloseRequested()) break;
			if (!loadCandidate || loadCandidate->AcceptedRig != scene.value()->AcceptedRigSnapshot())
			{
				scene.value()->FinishSessionLoad(false, "Load cutover changed; current session retained");
				discardCandidate();
			}
			else
			{
				auto& replacement = loadCandidate->Replacement;
				if (defaults) replacement->SetLogging(defaults->Logging);
				const auto playback = scene.value()->PlaybackForSessionLoad();
				const bool requestedPlayback = scene.value()->RequestedPlaybackForSessionLoad();
				const auto previousStream = scene.value()->GetAudioStreamParams();
				scene.value()->FinishSessionLoad(true);
				scene.value()->Shutdown(replacement.get());
				const bool teardownConfirmed = scene.value()->AudioTeardownConfirmed();
				if (scene.value()->JobThreadFailed()) break; // Keep outgoing failure for owner notification below.
				if (window.CloseRequested()) break;
				rigDefaultSave.PollLoadedPath(scene.value()->Identity()); // Replacement carries this accepted rig.
				window.ReplaceScene(*replacement);
				scene = std::move(replacement);
				const auto skipped = loadCandidate->Skipped;
				const auto recovered = loadCandidate->Recovered;
				loadCandidate.reset();
				rigDefaultSave.InvalidateSavedRevision();
				vst::DrainUiThreadDestroyQueue();
				scene.value()->Controls().SetSessionSaveFolder(utils::GetParentDirectory(pendingJamPath));
				scene.value()->Controls().SetCurrentJamPath(pendingJamPath);
				configureDefaultJamSave();
				const bool activated = window.ActivatePreparedSession(playback, previousStream, teardownConfirmed,
					requestedPlayback);
				if (window.CloseRequested()) break;
				globalConsoleKeys = {};
				globalCapture = activated && scene.value()->InitGlobalKeyCapture();
				using Playback = audio::AudioHost::InitialPlayback;
				std::string status = "Loaded session";
				if (recovered.AudioLoops || recovered.MidiStreams || recovered.VstPlugins)
					status += " (recovered " + std::to_string(recovered.AudioLoops) + " WAV, " +
						std::to_string(recovered.MidiStreams) + " MIDI, " + std::to_string(recovered.VstPlugins) + " VST paths)";
				if (recovered.PendingMidiRacks)
					status += "; MIDI racks awaiting activation: " + std::to_string(recovered.PendingMidiRacks);
				if (skipped.AudioLoops || skipped.MidiStreams || skipped.VstPlugins)
					status += " (skipped " + std::to_string(skipped.AudioLoops) + " WAV, " +
						std::to_string(skipped.MidiStreams) + " MIDI, " + std::to_string(skipped.VstPlugins) + " VST)";
				if (!activated) status += "; session worker unavailable, restart to recover audio";
				else if (!teardownConfirmed) status += "; previous audio device could not close, restart to recover audio";
				else if (scene.value()->PlaybackForSessionLoad() == Playback::Offline) status += "; audio stopped, retry available";
				else if (scene.value()->PlaybackForSessionLoad() == Playback::Paused) status += "; audio paused";
				scene.value()->Controls().ReportFileOutcome(status);
			}
		}
		else if (loadCandidate && !scene.value()->SessionLoadPending()) discardCandidate();

		if (rigDefaultSave.Poll(*scene.value(), window.GetWindowHandle(), *defaults)) { rigReadyForDefaults = true; defaultsValid = true; hardwareDefaults->store(std::make_shared<const io::InitFile>(*defaults), std::memory_order_release); }
		if (!rigDefaultSave.Busy() && scene.value()->ConsumeRigSaveRequest())
			rigDefaultSave.Start(*scene.value(), window.GetWindowHandle(), *defaults, scene.value()->Controls().RequestedRigSaveMode());
		window.Render();
		window.Swap();
		if (!startupCompletionArmed)
		{
			startupCompletionArmed = true;
			scene.value()->CompleteStartupWhenIdle([startupJobsFinished] {
				startupJobsFinished->store(true, std::memory_order_release);
			});
		}
		if (!consoleCreationAttempted)
		{
			consoleCreationAttempted = true;
			if (!consoleWindow.CreateHidden(hInstance))
				std::cerr << "[CONSOLE] Could not create native command window.\n";
			else if (pendingConsoleToggle) consoleWindow.Toggle();
			else if (!explicitConsoleAction && defaults && defaults->ConsoleAutoStart) consoleWindow.ShowPassive(window.GetWindowHandle());
		}

		// Destroy any VST plugins that failed to load on the job thread.
		// They were PreInit'd on this thread, so cleanup must run here too.
		vst::DrainUiThreadDestroyQueue();
	}

	// Shutdown stops the audio callback before it closes VST editor windows and
	// releases their plugins, while this main thread's COM STA is still valid.
	consoleCommands.Close();
	for (auto& job : loadFiles) job.Cancellation.request_stop();
	scene.value()->Shutdown();
	discardCandidate();
	loadFiles.clear();
	consoleWindow.RetainOutputForExit(*consoleLines);
	consoleWindow.Destroy();

	const bool jobThreadFailed = scene.value()->JobThreadFailed();
	reportJobFailure();
	if (!jobThreadFailed && rigDefaultSave.Poll(*scene.value(), window.GetWindowHandle(), *defaults, false)) { rigReadyForDefaults = true; defaultsValid = true; hardwareDefaults->store(std::make_shared<const io::InitFile>(*defaults), std::memory_order_release); }
	if (!jobThreadFailed && defaultsValid && rigReadyForDefaults && jamReadyForDefaults)
	{
		auto savedDefaults = defaults.value();
		const auto restoreConfig = window.GetRestoreConfig();
		savedDefaults.WinPos = restoreConfig.Position;
		savedDefaults.WinSize = restoreConfig.Size;

		std::stringstream savedDefaultsStream;
		InitFile::ToStream(savedDefaults, savedDefaultsStream);
		if (!UpdateIni(initPath, savedDefaultsStream.str()))
			std::cerr << "[BOOT] Failed to save defaults atomically: " << EncodeUtf8(initPath) << std::endl;
	}

	releaseSceneAndWindow();

	const auto exitCode = active ? 0 : static_cast<int>(msg.wParam);
	return jobThreadFailed ? 1 : exitCode;
	}
	catch (const std::exception& error)
	{
		drainBackendDiagnostics();
		std::cerr << "[ERROR][app] unexpected startup/runtime exception: " << error.what() << std::endl;
	}
	catch (...)
	{
		drainBackendDiagnostics();
		std::cerr << "[ERROR][app] unexpected startup/runtime exception; exiting" << std::endl;
	}
	return -1;
}
