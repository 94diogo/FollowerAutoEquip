#include "PCH.h"

#include "Combat.h"
#include "Loot.h"
#include "Trade.h"
#include "Reads.h"
#include "RealCast.h"

#include <spdlog/sinks/basic_file_sink.h>

#include <filesystem>
#include <string>

namespace
{
	void InitLogFile()
	{
		auto path = SKSE::log::log_directory();
		if (!path) {
			return;
		}
		*path /= "FollowerAutoEquipNative.log";
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
		auto logger = std::make_shared<spdlog::logger>("fae", std::move(sink));
		logger->set_level(spdlog::level::info);
		logger->flush_on(spdlog::level::info);  // every line at once: the lines before a crash are the ones that matter
		logger->set_pattern("[FAE native] %v");
		spdlog::set_default_logger(std::move(logger));
	}

	void InitLog()
	{
		// a log that can't be opened (the file held by another program) never stops the game: no log then
		try {
			InitLogFile();
		} catch (...) {
		}
	}

	// (2.16) the scripts' log (Data/SKSE/Plugins/FollowerAutoEquip.log, FAE_Controller.Log) grows with every game: over
	// 1 MB at start it becomes FollowerAutoEquip.1.log (the older ones .2 and .3, the oldest dropped), before any script
	// writes to it. Nothing here ever stops the game
	void RotateScriptLog()
	{
		namespace fs = std::filesystem;
		std::error_code ec;
		const fs::path  dir = fs::path("Data") / "SKSE" / "Plugins";
		const fs::path  log = dir / "FollowerAutoEquip.log";
		const auto      size = fs::file_size(log, ec);
		if (ec || size < 1024 * 1024) {
			return;
		}
		const auto old = [&](int a_n) { return dir / ("FollowerAutoEquip." + std::to_string(a_n) + ".log"); };
		fs::remove(old(3), ec);
		fs::rename(old(2), old(3), ec);
		fs::rename(old(1), old(2), ec);
		ec.clear();
		fs::rename(log, old(1), ec);
		spdlog::info("scripts' log: {} KB moved to FollowerAutoEquip.1.log{}", size / 1024, ec ? " (failed: " + ec.message() + ")" : "");
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	InitLog();
	// (review 2.14) built without VR: on Skyrim VR (1.4.x) step aside before anything reads the address library, so the
	// scripts do the work there instead of the game stopping at start
	if (const auto rt = a_skse->RuntimeVersion(); rt.major() == 1 && rt.minor() == 4) {
		spdlog::info("Skyrim VR {}: not loaded, the scripts do the work", rt.string());
		return false;
	}
	SKSE::Init(a_skse, false);  // our own logger: CommonLib's would replace it
	spdlog::info("loaded, game {}", a_skse->RuntimeVersion().string());
	RotateScriptLog();


	auto* papyrus = SKSE::GetPapyrusInterface();
	if (!papyrus || !papyrus->Register(fae::reads::Register) || !papyrus->Register(fae::combat::Register) || !papyrus->Register(fae::loot::Register) || !papyrus->Register(fae::trade::Register)) {
		spdlog::error("could not register the Papyrus functions");
		return false;
	}
	// (2.16) room for the staff charge fix's two rewritten calls and their stubs (Combat.cpp, staff::Install)
	SKSE::AllocTrampoline(1 << 7);
	// (2.14) stage 3: the spell check hooked now (vtables), the events once the data is loaded
	fae::combat::Install();
	fae::realcast::InstallHold();  // (2.19) after the combat hooks: the hold wraps their scores
	if (auto* messaging = SKSE::GetMessagingInterface()) {
		messaging->RegisterListener([](SKSE::MessagingInterface::Message* a_msg) {
			if (!a_msg) {
				return;
			}
			if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
				fae::combat::RegisterSinks();
				fae::trade::RegisterSinks();
				fae::realcast::StartThread();
			} else if (a_msg->type == SKSE::MessagingInterface::kPreLoadGame || a_msg->type == SKSE::MessagingInterface::kNewGame) {
				fae::combat::Reset();
				fae::realcast::Reset();
			} else if (a_msg->type == SKSE::MessagingInterface::kSaveGame) {
				fae::realcast::EndAll("save");  // (2.19) no lent spell in the save
			}
		});
	}
	return true;
}
