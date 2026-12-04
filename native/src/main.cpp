#include "PCH.h"

#include "Combat.h"
#include "Loot.h"
#include "Trade.h"
#include "Reads.h"

#include <spdlog/sinks/basic_file_sink.h>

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
		logger->flush_on(spdlog::level::info);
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

	auto* papyrus = SKSE::GetPapyrusInterface();
	if (!papyrus || !papyrus->Register(fae::reads::Register) || !papyrus->Register(fae::combat::Register) || !papyrus->Register(fae::loot::Register) || !papyrus->Register(fae::trade::Register)) {
		spdlog::error("could not register the Papyrus functions");
		return false;
	}
	// (2.14) stage 3: the spell check hooked now (vtables), the events once the data is loaded
	fae::combat::Install();
	if (auto* messaging = SKSE::GetMessagingInterface()) {
		messaging->RegisterListener([](SKSE::MessagingInterface::Message* a_msg) {
			if (!a_msg) {
				return;
			}
			if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
				fae::combat::RegisterSinks();
				fae::trade::RegisterSinks();
			} else if (a_msg->type == SKSE::MessagingInterface::kPreLoadGame || a_msg->type == SKSE::MessagingInterface::kNewGame) {
				fae::combat::Reset();
			}
		});
	}
	return true;
}
