#include "PCH.h"

#include "Reads.h"

#include <array>
#include <format>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

// The reads Follower Auto Equip makes of the whole load order at load (stage 1 of docs/ANALISE-DLL-HIBRIDO.md). Each
// function gives Papyrus the same answer the Papyrus loop gives (FAE_Controller.LoadOrderSig and BuildTomeSpells,
// FAE_Extra.BuildCookbook, FAE_Party.BuildAlchemy), in the same order: the game's own form lists, read in memory.
// Nothing here changes the game. The filters that need the mod's own lists stay in Papyrus.

namespace fae::reads
{
	namespace
	{
		constexpr auto kScript = "FAE_Native"sv;
		// raised whenever a function's meaning changes: FAE_Native.psc's NATIVE_API must match (an old .pex with a new
		// DLL, or the other way round, falls back to the Papyrus reads)
		constexpr std::int32_t kApiVersion = 22; // 22: a scripted heal shown as a real cast (CastShow, CastShowBusy, RealCast.cpp); 21: the spells a member cast, by school (TakeCasts), the hits they dealt, blocked or took (TakeHits), an interface sound (UiSound) (Combat.cpp); 20: a healing circle near an actor (InHealCircle, Loot.cpp), the FAI's summons left out of the summon cap (Combat.cpp); 19: spells the AI would waste held back, a staff's charge with perks, a carried weapon's charge (Loot.cpp), the AI's use of a spell, the real carry limit, the combat list refreshed (Combat.cpp); 18: a plugin's name as its file spells it, no extension (PluginTitle); 17: an alias that watches the gear tagged "alias-eq" (TugSource); 16: who else drives a follower (TugSource); 15: the group sale's first sort (SaleCandidates, Loot.cpp); 14: the charge of a worn weapon set on the item (Loot.cpp); 13: soul gems read one by one, the soul a gem the player filled included (Loot.cpp); 12: a fallen follower stood up (Combat.cpp); 11: the click in the trade window (Trade.cpp); 10: the weapon bound; 9: the armor bound for the weighing (items 1 and 2), a body's armor settled in one call; 8: equips seen at once, the game's combat read for the fight's end, Item Equip Restrictor's keywords read before an equip, ash piles and weapons dropped next to a body (Loot.cpp); 7: best spell of each magic role, summons capped; 5: spells by role and helmet only in combat (Combat.cpp); 6: the Archer's melee check, the Healer's heal score

		bool IsMisc(const RE::TESForm* a_form)
		{
			// Papyrus "as MiscObject": its children too (SoulGem, Key, Apparatus, ConstructibleObject extend MiscObject)
			return a_form && (a_form->Is(RE::FormType::Misc) || a_form->Is(RE::FormType::SoulGem) ||
								 a_form->Is(RE::FormType::KeyMaster) || a_form->Is(RE::FormType::Apparatus) ||
								 a_form->Is(RE::FormType::ConstructibleObject));
		}

		std::uint32_t NumIngredients(const RE::BGSConstructibleObject* a_co)
		{
			return a_co->requiredItems.containerObjects ? a_co->requiredItems.numContainerObjects : 0;
		}

		RE::TESForm* FirstIngredient(const RE::BGSConstructibleObject* a_co)
		{
			if (NumIngredients(a_co) == 0 || !a_co->requiredItems.containerObjects[0]) {
				return nullptr;
			}
			return a_co->requiredItems.containerObjects[0]->obj;
		}

		// ---- the recipes (FAE_Extra.BuildCookbook's loop), read once by ScanRecipes and handed out by the getters
		struct RecipeScan
		{
			std::vector<RE::TESForm*>                  temperPieces;
			std::vector<RE::TESForm*>                  temperMats;
			std::vector<RE::TESForm*>   ammo;
			std::vector<RE::TESForm*>                  forgePieces;
			std::vector<RE::TESForm*>   forgeRecipes;
			std::vector<RE::TESForm*>                  smeltOut;
			std::vector<RE::TESForm*>   tan;
			std::vector<RE::TESForm*>   dishes;
			// (lookups) each piece's tempering material and forge recipe, from the same lists
			std::unordered_map<RE::TESForm*, RE::TESForm*> temperOf;
			std::unordered_map<RE::TESForm*, RE::TESForm*> forgeOf;
			bool done = false;
		};

		std::mutex g_lock;
		RecipeScan g_scan;

		// ------------------------------------------------------------------ Papyrus functions
		std::int32_t ApiVersion(RE::StaticFunctionTag*)
		{
			return kApiVersion;
		}

		// FAE_Controller.LoadOrderSig, the same rule (each plugin name's length and its place, full then light), so a
		// save keeps its recipes whether the DLL is there or not
		RE::BSFixedString LoadOrderSig(RE::StaticFunctionTag*)
		{
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!data) {
				return ""sv;
			}
			const auto& files = data->compiledFileCollection.files;
			const auto& lightFiles = data->compiledFileCollection.smallFiles;
			std::int32_t h = 7;
			std::int32_t i = 0;
			for (auto* file : files) {
				const auto len = file ? static_cast<std::int32_t>(std::strlen(file->fileName)) : 0;
				h = (h * 31 + len + i) % 1000003;
				++i;
			}
			i = 0;
			for (auto* file : lightFiles) {
				const auto len = file ? static_cast<std::int32_t>(std::strlen(file->fileName)) : 0;
				h = (h * 31 + len + i) % 1000003;
				++i;
			}
			return std::format("fae-index-4|{}|{}|{}", files.size(), lightFiles.size(), h);
		}

		// FAE_Controller.BuildTomeSpells: the list kept in the save (a_keep, as it was), then each spell a spell tome
		// teaches that isn't there yet, in the books' order: the list only grows, as the Papyrus loop
		std::vector<RE::TESForm*> TomeSpells(RE::StaticFunctionTag*, std::vector<RE::TESForm*> a_keep)
		{
			std::vector<RE::TESForm*> out;
			std::unordered_set<RE::TESForm*> seen;
			for (auto* kept : a_keep) {
				if (kept && seen.insert(kept).second) {
					out.push_back(kept);
				}
			}
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!data) {
				return out;
			}
			for (auto* book : data->GetFormArray<RE::TESObjectBOOK>()) {
				if (!book || !book->TeachesSpell()) {
					continue;
				}
				RE::TESForm* spell = book->GetSpell();
				if (spell && seen.insert(spell).second) {
					out.push_back(spell);
				}
			}
			spdlog::info("tomes: {} spells", out.size());
			return out;
		}

		std::int32_t Scan(RE::BGSKeyword* a_wheel, RE::BGSKeyword* a_table, RE::BGSKeyword* a_forge,
			RE::BGSKeyword* a_smelter, RE::BGSKeyword* a_tan);

		// FAE_Extra.BuildCookbook's loop over every constructible object, by the station's keyword. Returns how many
		// recipes were read (-1: no data handler)
		std::int32_t ScanRecipes(RE::StaticFunctionTag*, RE::BGSKeyword* a_wheel, RE::BGSKeyword* a_table,
			RE::BGSKeyword* a_forge, RE::BGSKeyword* a_smelter, RE::BGSKeyword* a_tan)
		{
			return Scan(a_wheel, a_table, a_forge, a_smelter, a_tan);
		}

		std::int32_t Scan(RE::BGSKeyword* a_wheel, RE::BGSKeyword* a_table, RE::BGSKeyword* a_forge,
			RE::BGSKeyword* a_smelter, RE::BGSKeyword* a_tan)
		{
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!data) {
				return -1;
			}
			RecipeScan scan;
			std::unordered_set<RE::TESForm*> tempered;  // the first recipe wins
			std::unordered_set<RE::TESForm*> forged;
			std::unordered_set<RE::TESForm*> bars;
			std::int32_t read = 0;
			for (auto* co : data->GetFormArray<RE::BGSConstructibleObject>()) {
				++read;
				if (!co || !co->benchKeyword) {
					continue;  // not a station recipe
				}
				auto* wb = co->benchKeyword;
				auto* made = co->createdItem;
				if (wb == a_wheel || wb == a_table) {
					// tempering: the piece's material is the first item (only a misc object counts)
					if (made && !tempered.contains(made) && NumIngredients(co) > 0) {
						auto* first = FirstIngredient(co);
						if (IsMisc(first)) {
							tempered.insert(made);
							scan.temperPieces.push_back(made);
							scan.temperMats.push_back(first);
						}
					}
				} else if (wb == a_forge) {
					if (made && made->Is(RE::FormType::Ammo)) {
						scan.ammo.push_back(co);  // Papyrus checks AmmoRecipeOk
					} else if (made && (made->Is(RE::FormType::Weapon) || made->Is(RE::FormType::Armor)) &&
							   forged.insert(made).second) {
						scan.forgePieces.push_back(made);
						scan.forgeRecipes.push_back(co);
					}
				} else if (wb == a_smelter) {
					if (made && bars.insert(made).second) {
						scan.smeltOut.push_back(made);
					}
				} else if (wb == a_tan) {
					if (NumIngredients(co) == 1 && IsMisc(made) && IsMisc(FirstIngredient(co))) {
						scan.tan.push_back(co);  // Papyrus drops what is itself made at the rack
					}
				} else if (made && made->Is(RE::FormType::AlchemyItem) && NumIngredients(co) > 0) {
					scan.dishes.push_back(co);  // a dish at any other station; Papyrus applies the food and allowed checks
				}
			}
			for (std::size_t k = 0; k < scan.temperPieces.size(); ++k) {
				scan.temperOf.emplace(scan.temperPieces[k], scan.temperMats[k]);
			}
			for (std::size_t k = 0; k < scan.forgePieces.size(); ++k) {
				scan.forgeOf.emplace(scan.forgePieces[k], scan.forgeRecipes[k]);
			}
			scan.done = true;
			spdlog::info("recipes: {} read; {} tempered pieces, {} ammo, {} forged pieces, {} bars, {} hides, {} dish candidates",
				read, scan.temperPieces.size(), scan.ammo.size(), scan.forgePieces.size(), scan.smeltOut.size(),
				scan.tan.size(), scan.dishes.size());
			std::scoped_lock l{ g_lock };
			g_scan = std::move(scan);
			return read;
		}

		std::vector<RE::TESForm*> TemperPieces(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			return g_scan.temperPieces;
		}
		std::vector<RE::TESForm*> TemperMats(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			return g_scan.temperMats;
		}
		std::vector<RE::TESForm*> AmmoRecipes(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			return g_scan.ammo;
		}
		std::vector<RE::TESForm*> ForgePieces(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			return g_scan.forgePieces;
		}
		std::vector<RE::TESForm*> ForgeRecipes(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			return g_scan.forgeRecipes;
		}
		std::vector<RE::TESForm*> SmeltOut(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			return g_scan.smeltOut;
		}
		std::vector<RE::TESForm*> TanRecipes(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			return g_scan.tan;
		}
		std::vector<RE::TESForm*> DishRecipes(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			return g_scan.dishes;
		}

		// FAE_Extra.PlainIngredients: no missing item and no FormList among the materials
		bool PlainIngredients(const RE::BGSConstructibleObject* a_co)
		{
			const auto n = NumIngredients(a_co);
			for (std::uint32_t k = 0; k < n; ++k) {
				auto* entry = a_co->requiredItems.containerObjects[k];
				auto* it = entry ? entry->obj : nullptr;
				if (!it || it->Is(RE::FormType::FormList)) {
					return false;
				}
			}
			return true;
		}

		// FAE_Extra.AmmoRecipeOk: playable ammo from plain misc materials, none worth 200 gold or more
		bool AmmoRecipeOk(const RE::BGSConstructibleObject* a_co)
		{
			auto* ammo = a_co->createdItem;
			if (!ammo || !ammo->Is(RE::FormType::Ammo) || !ammo->GetPlayable()) {
				return false;
			}
			const auto n = NumIngredients(a_co);
			if (n == 0 || !PlainIngredients(a_co)) {
				return false;
			}
			for (std::uint32_t k = 0; k < n; ++k) {
				auto* it = a_co->requiredItems.containerObjects[k]->obj;
				if (!IsMisc(it) || it->GetGoldValue() >= 200) {
					return false;
				}
			}
			return true;
		}

		// FAE_Extra.IsFoodHere: a food (Potion.IsFood: the food flag) or a potion sold as food
		bool IsFoodHere(RE::AlchemyItem* a_food, RE::BGSKeyword* a_vendorFood)
		{
			if (!a_food) {
				return false;
			}
			if (a_food->data.flags.any(RE::AlchemyItem::AlchemyFlag::kFoodItem)) {
				return true;
			}
			return a_vendorFood && a_food->HasKeyword(a_vendorFood);
		}

		// BuildCookbook's ammo after AmmoRecipeOk, in the game's order
		std::vector<RE::TESForm*> FinalAmmo(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			std::vector<RE::TESForm*> out;
			for (auto* f : g_scan.ammo) {
				auto* co = f ? f->As<RE::BGSConstructibleObject>() : nullptr;
				if (co && AmmoRecipeOk(co)) {
					out.push_back(co);
				}
			}
			return out;
		}

		// BuildCookbook's rack recipes after MadeAtRack: never one whose material is itself made at the rack
		std::vector<RE::TESForm*> FinalTan(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			std::unordered_set<RE::TESForm*> madeAtRack;
			for (auto* f : g_scan.tan) {
				auto* co = f ? f->As<RE::BGSConstructibleObject>() : nullptr;
				if (co && co->createdItem) {
					madeAtRack.insert(co->createdItem);
				}
			}
			std::vector<RE::TESForm*> out;
			for (auto* f : g_scan.tan) {
				auto* co = f ? f->As<RE::BGSConstructibleObject>() : nullptr;
				if (co && !madeAtRack.contains(FirstIngredient(co))) {
					out.push_back(co);
				}
			}
			return out;
		}

		// BuildCookbook's dishes: a food (IsFoodHere), on the allowed list (a_allowed: FAE_CookAllow), plain materials
		std::vector<RE::TESForm*> FinalDishes(RE::StaticFunctionTag*, std::vector<RE::TESForm*> a_allowed)
		{
			std::unordered_set<RE::TESForm*> allowed(a_allowed.begin(), a_allowed.end());
			auto* vendorFood = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("VendorItemFood");
			std::scoped_lock l{ g_lock };
			std::vector<RE::TESForm*> out;
			for (auto* f : g_scan.dishes) {
				auto* co = f ? f->As<RE::BGSConstructibleObject>() : nullptr;
				if (!co || !allowed.contains(co) || !PlainIngredients(co)) {
					continue;
				}
				auto* food = co->createdItem ? co->createdItem->As<RE::AlchemyItem>() : nullptr;
				if (IsFoodHere(food, vendorFood)) {
					out.push_back(co);
				}
			}
			return out;
		}

		// the lookups need the lists of this game session: a session whose save kept its recipes (same load order) never ran
		// ScanRecipes, so the first lookup reads them (the stations' keywords by their editor IDs, as Keyword.GetKeyword)
		void EnsureScanned()
		{
			{
				std::scoped_lock l{ g_lock };
				if (g_scan.done) {
					return;
				}
			}
			using K = RE::BGSKeyword;
			Scan(RE::TESForm::LookupByEditorID<K>("CraftingSmithingSharpeningWheel"),
				RE::TESForm::LookupByEditorID<K>("CraftingSmithingArmorTable"),
				RE::TESForm::LookupByEditorID<K>("CraftingSmithingForge"),
				RE::TESForm::LookupByEditorID<K>("CraftingSmelter"),
				RE::TESForm::LookupByEditorID<K>("CraftingTanningRack"));
		}

		// FAE_Extra.TemperMaterial: the material the game tempers this piece with (None: no tempering recipe)
		RE::TESForm* TemperMatOf(RE::StaticFunctionTag*, RE::TESForm* a_piece)
		{
			if (!a_piece) {
				return nullptr;
			}
			EnsureScanned();
			std::scoped_lock l{ g_lock };
			const auto it = g_scan.temperOf.find(a_piece);
			return it != g_scan.temperOf.end() ? it->second : nullptr;
		}

		// FAE_Extra.ForgeQty: the forge recipe that makes this piece (None: none)
		RE::TESForm* ForgeRecipeOf(RE::StaticFunctionTag*, RE::TESForm* a_piece)
		{
			if (!a_piece) {
				return nullptr;
			}
			EnsureScanned();
			std::scoped_lock l{ g_lock };
			const auto it = g_scan.forgeOf.find(a_piece);
			return it != g_scan.forgeOf.end() ? it->second : nullptr;
		}

		// FAE_Party.BuildAlchemy: the playable ingredients (never akExclude) with one of these effects, in the game's
		// order. One effect: that kind's list; several: the union (FAE_AlchIng)
		std::vector<RE::TESForm*> IngredientsWithEffects(RE::StaticFunctionTag*,
			std::vector<RE::EffectSetting*> a_effects, RE::TESForm* a_exclude)
		{
			std::vector<RE::TESForm*> out;
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!data) {
				return out;
			}
			std::unordered_set<RE::EffectSetting*> wanted;
			for (auto* fx : a_effects) {
				if (fx) {
					wanted.insert(fx);
				}
			}
			if (wanted.empty()) {
				return out;
			}
			for (auto* ing : data->GetFormArray<RE::IngredientItem>()) {
				if (!ing || ing == a_exclude || !ing->GetPlayable()) {
					continue;
				}
				for (auto* effect : ing->effects) {
					if (effect && effect->baseEffect && wanted.contains(effect->baseEffect)) {
						out.push_back(ing);
						break;
					}
				}
			}
			return out;
		}
	}

	namespace
	{
		// (2.15, the compatibility wildcard) the game itself, this mod's own family and the mods it already has rules for
		// (FAE_Controller's optional mods) are never a rival
		bool BaseOrOwn(std::string_view a_name)
		{
			static constexpr std::array<std::string_view, 22> kNames{ "Skyrim.esm"sv, "Update.esm"sv, "Dawnguard.esm"sv, "HearthFires.esm"sv,
				"Dragonborn.esm"sv, "Unofficial Skyrim Special Edition Patch.esp"sv, "ccQDRSSE001-SurvivalMode.esl"sv, "FollowerAutoEquip.esp"sv,
				"FollowerAutoInstinct.esp"sv, "nwsFollowerFramework.esp"sv, "SFF.esp"sv, "EFFCore.esm"sv, "AmazingFollowerTweaks.esp"sv, "iAFT.esp"sv,
				"UFO - Ultimate Follower Overhaul.esp"sv, "Horde.esp"sv, "FollowerLoot.esp"sv, "FollowerForage.esp"sv, "FollowerLivePackage.esp"sv,
				"FollowerWander2.esp"sv, "Wayfarer.esp"sv, "Dynamic Follower Banter.esp"sv };
			for (auto n : kNames) {
				if (a_name.size() == n.size() && std::equal(a_name.begin(), a_name.end(), n.begin(), [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); })) {
					return true;
				}
			}
			return false;
		}

		// a_own: the plugin that made the follower (their own mod's quests and packages are tagged "own", never a rival:
		// a custom follower sits in their own quest's alias, and the game's AI putting a piece back on must not blame it)
		void AddFile(std::vector<std::string>& a_out, const RE::TESForm* a_form, std::string_view a_tag, std::string_view a_own)
		{
			const auto* file = a_form ? a_form->GetFile(0) : nullptr;
			if (!file) {
				return;
			}
			std::string_view name{ file->fileName };
			if (name.empty() || BaseOrOwn(name)) {
				return;
			}
			if (name == a_own) {
				a_tag = "own"sv;
			}
			// (2.15, test 11/12) one part per plugin and tag: a mod that holds the follower in an alias AND runs its package
			// on them gives both parts (only the first one kept hid the package from the package rival check)
			for (auto& have : a_out) {
				if (have.starts_with(name) && have.size() > name.size() && have[name.size()] == ':') {
					const std::string_view tail{ have.data() + name.size() + 1, have.size() - name.size() - 1 };
					if (tail == a_tag || (a_tag == "alias"sv && tail == "alias-eq"sv)) {
						return;
					}
					if (a_tag == "alias-eq"sv && tail == "alias"sv) {
						have += "-eq"; // the same plugin seen again, this time with a script that watches the gear
						return;
					}
				}
			}
			a_out.push_back(std::format("{}:{}", name, a_tag));
		}

		// (2.15, test 11/12: Immersive Citizens holds most NPCs in an alias and was blamed for a test rival's undoing) an alias
		// whose script reacts when the follower puts on or takes off a piece: the one most likely to undo FAE's equip
		bool AliasWatchesGear(const RE::BGSBaseAlias* a_alias)
		{
			auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
			if (!a_alias || !policy) {
				return false;
			}
			const auto handle = policy->GetHandleForObject(RE::BGSRefAlias::VMTYPEID, a_alias);
			if (handle == policy->EmptyHandle()) {
				return false;
			}
			RE::BSSpinLockGuard guard{ vm->attachedScriptsLock };
			const auto it = vm->attachedScripts.find(handle);
			if (it == vm->attachedScripts.end()) {
				return false;
			}
			for (const auto& script : it->second) {
				const auto* object = script.get();
				for (auto* info = object ? object->GetTypeInfo() : nullptr; info; info = info->GetParent()) {
					// (2.15, test 11/12) the game's own alias types declare these events empty: only the mod's scripts count
					const char* typeName = info->GetName();
					if (typeName && (_stricmp(typeName, "ReferenceAlias") == 0 || _stricmp(typeName, "Alias") == 0)) {
						break;
					}
					const auto* funcs = info->GetMemberFuncIter();
					for (std::uint32_t i = 0; funcs && i < info->GetNumMemberFuncs(); ++i) {
						if (!funcs[i].func) {
							continue;
						}
						const std::string_view fn{ funcs[i].func->GetName().c_str() };
						if (_stricmp(fn.data(), "OnObjectEquipped") == 0 || _stricmp(fn.data(), "OnObjectUnequipped") == 0) {
							return true;
						}
					}
				}
			}
			return false;
		}

		// (2.15, docs/PLANO-2.15.md) the plugins other than the game and this mod that hold the follower now: quests with
		// them in an alias, the AI package running, the default outfit. "plugin:alias|plugin:package|...", "" when none
		RE::BSFixedString TugSource(RE::StaticFunctionTag*, RE::Actor* a_actor)
		{
			if (!a_actor) {
				return ""sv;
			}
			std::vector<std::string> out;
			std::string_view own;
			if (const auto* base = a_actor->GetActorBase()) {
				if (const auto* baseFile = base->GetFile(0)) {
					own = baseFile->fileName;
				}
			}
			if (const auto* xAliases = a_actor->extraList.GetByType<RE::ExtraAliasInstanceArray>()) {
				RE::BSReadLockGuard guard{ xAliases->lock };
				for (const auto* inst : xAliases->aliases) {
					if (inst && inst->quest) {
						AddFile(out, inst->quest, AliasWatchesGear(inst->alias) ? "alias-eq"sv : "alias"sv, own);
					}
				}
			}
			AddFile(out, a_actor->GetCurrentPackage(), "package"sv, own);
			if (const auto* npc = a_actor->GetActorBase(); npc && npc->defaultOutfit) {
				AddFile(out, npc->defaultOutfit, "outfit"sv, own);
			}
			std::string joined;
			for (const auto& one : out) {
				if (!joined.empty()) {
					joined += '|';
				}
				joined += one;
			}
			return joined;
		}

		// (2.15) the MCM's list of mods: a plugin's name as its file spells it, without the extension. The game keeps one
		// spelling per text whatever the case ("fae_rivaltest.esp" came back for FAE_RivalTest.esp); a name without the
		// extension is new text, so it keeps the file's own spelling. "" when no loaded plugin has that name
		RE::BSFixedString PluginTitle(RE::StaticFunctionTag*, RE::BSFixedString a_plugin)
		{
			const std::string_view want{ a_plugin.c_str() ? a_plugin.c_str() : "" };
			auto* dh = RE::TESDataHandler::GetSingleton();
			if (want.empty() || !dh) {
				return ""sv;
			}
			for (const auto* file : dh->files) {
				if (!file) {
					continue;
				}
				const std::string_view name{ file->fileName };
				if (name.size() == want.size() && std::equal(name.begin(), name.end(), want.begin(), [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); })) {
					const auto dot = name.rfind('.');
					return std::string{ dot == std::string_view::npos ? name : name.substr(0, dot) };
				}
			}
			return ""sv;
		}
	}

	bool Register(RE::BSScript::IVirtualMachine* a_vm)
	{
		// default flag: run on the next frame like any native that isn't marked thread-safe
		a_vm->RegisterFunction("ApiVersion", kScript, ApiVersion, true);  // a constant: safe from any thread, no frame wait
		a_vm->RegisterFunction("LoadOrderSig", kScript, LoadOrderSig);
		a_vm->RegisterFunction("TugSource", kScript, TugSource);
		a_vm->RegisterFunction("PluginTitle", kScript, PluginTitle);
		a_vm->RegisterFunction("TomeSpells", kScript, TomeSpells);
		a_vm->RegisterFunction("ScanRecipes", kScript, ScanRecipes);
		a_vm->RegisterFunction("TemperPieces", kScript, TemperPieces);
		a_vm->RegisterFunction("TemperMats", kScript, TemperMats);
		a_vm->RegisterFunction("AmmoRecipes", kScript, AmmoRecipes);
		a_vm->RegisterFunction("ForgePieces", kScript, ForgePieces);
		a_vm->RegisterFunction("ForgeRecipes", kScript, ForgeRecipes);
		a_vm->RegisterFunction("SmeltOut", kScript, SmeltOut);
		a_vm->RegisterFunction("TanRecipes", kScript, TanRecipes);
		a_vm->RegisterFunction("DishRecipes", kScript, DishRecipes);
		a_vm->RegisterFunction("IngredientsWithEffects", kScript, IngredientsWithEffects);
		a_vm->RegisterFunction("FinalAmmo", kScript, FinalAmmo);
		a_vm->RegisterFunction("FinalTan", kScript, FinalTan);
		a_vm->RegisterFunction("FinalDishes", kScript, FinalDishes);
		// lookups asked piece by piece in loops: read-only (static game data, the cache under its lock), so no frame wait
		a_vm->RegisterFunction("TemperMatOf", kScript, TemperMatOf, true);
		a_vm->RegisterFunction("ForgeRecipeOf", kScript, ForgeRecipeOf, true);
		spdlog::info("Papyrus functions registered (FAE_Native, API {})", kApiVersion);
		return true;
	}
}
