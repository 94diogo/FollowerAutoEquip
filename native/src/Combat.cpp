#include "PCH.h"

#include "Combat.h"
#include "RealCast.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <optional>
#include <span>
#include <array>
#include <cstring>
#include <vector>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

// Stage 3 of docs/ANALISE-DLL-HIBRIDO.md: what only a plugin can do in combat.
//
// 1. Spells by role (item 5; the author, 02/12: Alteration armor for the Healer only; roles without magic cast no
//    spell, not even the follower's own; story followers keep theirs). The combat AI asks every spell it could use
//    "should I equip you?" (CombatInventoryItem::CheckShouldEquip, vtable slot 0x0F); for a follower FAE gave a mask
//    (FAE_Native.SetRoleSpells), a spell of a school outside the mask answers no. Nothing is removed from the follower:
//    a role change only changes the mask. Powers, shouts, scrolls, staffs and FAE's own spells are never filtered.
//
// 2. Helmet only in combat (MCM, off by default; removed in 2.12 because the game put the helmet back on): out of a
//    fight the helmet goes to the bag, in a fight it comes back on. The game putting it back on out of a fight (an
//    outfit, the AI's own pick) is caught by the equip event and undone at once. Papyrus keeps the stowed helmet in
//    the save (FAE_Helmet, told through the mod event FAE_HelmetChanged) and gives it back to the DLL at each load.

namespace fae::combat
{
	namespace
	{
		constexpr auto kScript = "FAE_Native"sv;

		// spell school bits, as FAE_Native.psc: 1 Alteration, 2 Conjuration, 4 Destruction, 8 Illusion,
		// 16 Restoration, 32 Alteration armor only (Oakflesh and the like)
		constexpr std::int32_t kAlteration = 1;
		constexpr std::int32_t kConjuration = 2;
		constexpr std::int32_t kDestruction = 4;
		constexpr std::int32_t kIllusion = 8;
		constexpr std::int32_t kRestoration = 16;
		constexpr std::int32_t kArmorOnly = 32;
		constexpr std::int32_t kBestHeal = 64;  // (item 7) the Healer: the stronger a heal, the more the AI wants it
		// (2.14, the author 02/12: the other magic roles too) the stronger the spell of the role's kind, the more the AI wants it
		constexpr std::int32_t kBestDamage = 128;   // damage, after the target's resistance to its element
		constexpr std::int32_t kBestSummon = 256;   // summons and raised dead, by their magicka cost
		constexpr std::int32_t kBestArmor = 512;    // Alteration armor (Oakflesh and the like)
		constexpr std::int32_t kBestWard = 1024;    // Restoration wards
		// (2.17.1, the author 16/12) attack spells only in their half of the magicka
		constexpr std::int32_t kAttackHigh = 2048;  // the Paladin: attacks while above half
		constexpr std::int32_t kAttackLow = 4096;   // the Healer: heals first, attacks only at or below half
		// (2.19, the author 17/12: "paladino deve a todo momento estar com um escudo na mão, alterando apenas entre arma e
		// magia"; "espadachim arcano, deve a todo momento estar com uma arma de uma mão equipada e a outra de magia") which
		// hand a spell may go in, so the other one keeps its piece
		constexpr std::int32_t kSpellRightOnly = 8192;   // the Paladin: the shield stays in the left hand
		constexpr std::int32_t kSpellLeftOnly = 16384;   // the Spellsword: the one-hander stays in the right hand
		constexpr std::int32_t kOneHandBound = 32768;    // (2.19) Spellsword, Summoner: bound weapons of one hand only
		constexpr RE::FormID   kRightHandSlot = 0x13F42;
		constexpr RE::FormID   kLeftHandSlot = 0x13F43;
		constexpr RE::FormID   kBothHandsSlot = 0x13F45;

		std::mutex                                     g_lock;
		std::unordered_map<RE::FormID, std::int32_t>   g_masks;    // actor -> allowed schools
		bool                                           g_helmets = false;
		std::unordered_map<RE::FormID, RE::FormID>     g_watch;    // actor -> stowed helmet (0: none stowed)
		std::unordered_set<std::uint64_t>              g_logged;   // (actor, spell) refusals already in the log
		std::unordered_map<RE::FormID, std::int32_t>   g_archers;  // (item 6) Archer -> 1 has ammo for their bow, 0 none
		std::atomic<bool>                              g_anyArcher{ false };  // (review) no lock for every melee check when none
		std::unordered_set<std::uint64_t>              g_healLogged;
		std::unordered_set<RE::FormID>                 g_members;  // (item 11) every member FAE told about (SetRoleSpells), story followers too
		std::unordered_set<RE::FormID>                 g_track;    // (item 9) members whose equips are watched (Papyrus asked once)
		std::unordered_set<RE::FormID>                 g_swapped;
		std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_told;  // (item 9) last event sent to Papyrus  // (item 9) members something was put on since Papyrus last asked
		std::int32_t                                   g_gen = 0;  // raised by each Reset: tasks queued before it do nothing
		// (2.19, the author 17/12: Lydia's Restoration never rose) spells a member cast, by school (actor << 3 | school
		// index 0-4), taken by Papyrus at the fight's end (TakeCasts) for the skill's practice
		std::unordered_map<std::uint64_t, std::int32_t> g_casts;
		// (2.19, the author 17/12: "reavaliar como todas as skills sobem ... de acordo com o uso correto delas") real hits by
		// member (actor << 3 | kind): 0 one-handed, 1 two-handed, 2 bow or crossbow dealt; 3 blocked, 4 taken; 5 sneak attacks
		std::unordered_map<std::uint64_t, std::int32_t> g_hits;
		std::unordered_set<std::uint64_t>               g_handLogged;  // (2.19) hand refusals already in the log: (actor, spell, hand)

		// ---------------------------------------------------------------- spells

		bool FromFAE(const RE::TESForm* a_form)
		{
			const auto* file = a_form ? a_form->GetFile(0) : nullptr;
			return file && file->GetFilename() == "FollowerAutoEquip.esp"sv;
		}

		bool IsArmorSpell(const RE::SpellItem* a_spell)
		{
			const auto* eff = a_spell->GetCostliestEffectItem();
			const auto* mgef = eff ? eff->baseEffect : nullptr;
			return mgef && mgef->data.primaryAV == RE::ActorValue::kDamageResist;
		}

		std::int32_t SchoolBit(RE::ActorValue a_av)
		{
			switch (a_av) {
			case RE::ActorValue::kAlteration:
				return kAlteration;
			case RE::ActorValue::kConjuration:
				return kConjuration;
			case RE::ActorValue::kDestruction:
				return kDestruction;
			case RE::ActorValue::kIllusion:
				return kIllusion;
			case RE::ActorValue::kRestoration:
				return kRestoration;
			default:
				return 0;
			}
		}

		// (2.19) the hand a spell would go in, against the role's hand rule. The combat inventory keeps one entry per hand
		// (itemSlot.equipSlot); "either hand" or none tells nothing and is let through
		// (2.19, the author 17/12: "espadachim pode invocar armas de uma mão, ficando com duas armas equipadas uma em cada
		// mão") a bound bow, crossbow or two-handed weapon would take both hands: refused under kOneHandBound
		bool BoundAllowed(RE::Actor* a_actor, RE::TESForm* a_item)
		{
			const auto* spell = a_actor && a_item ? a_item->As<RE::SpellItem>() : nullptr;
			if (!spell || spell->GetSpellType() != RE::MagicSystem::SpellType::kSpell || FromFAE(spell)) {
				return true;
			}
			std::int32_t mask = 0;
			{
				std::scoped_lock l{ g_lock };
				const auto it = g_masks.find(a_actor->GetFormID());
				if (it == g_masks.end()) {
					return true;
				}
				mask = it->second;
			}
			if (mask < 0 || (mask & kOneHandBound) == 0) {
				return true;
			}
			for (const auto* eff : spell->effects) {
				const auto* mgef = eff ? eff->baseEffect : nullptr;
				if (!mgef || mgef->GetArchetype() != RE::EffectArchetypes::ArchetypeID::kBoundWeapon) {
					continue;
				}
				const auto* weap = mgef->data.associatedForm ? mgef->data.associatedForm->As<RE::TESObjectWEAP>() : nullptr;
				if (weap && !(weap->IsOneHandedSword() || weap->IsOneHandedDagger() || weap->IsOneHandedAxe() || weap->IsOneHandedMace())) {
					const auto key = (static_cast<std::uint64_t>(a_actor->GetFormID()) << 32) | spell->GetFormID();
					bool first = false;
					{
						std::scoped_lock l{ g_lock };
						first = g_handLogged.insert(key * 4).second;
					}
					if (first) {
						spdlog::info("bound: {:08X} won't cast {:08X} {} (a weapon for both hands)", a_actor->GetFormID(), spell->GetFormID(), spell->GetName());
					}
					return false;
				}
			}
			return true;
		}

		bool HandAllowed(RE::Actor* a_actor, const RE::CombatInventoryItem* a_this)
		{
			if (!a_actor || !a_this || !a_this->item) {
				return true;
			}
			const auto* spell = a_this->item->As<RE::SpellItem>();
			if (!spell || spell->GetSpellType() != RE::MagicSystem::SpellType::kSpell || FromFAE(spell)) {
				return true;
			}
			std::int32_t mask = 0;
			{
				std::scoped_lock l{ g_lock };
				const auto it = g_masks.find(a_actor->GetFormID());
				if (it == g_masks.end()) {
					return true;
				}
				mask = it->second;
			}
			if (mask <= 0 || (mask & (kSpellRightOnly | kSpellLeftOnly)) == 0) {
				return true;
			}
			const auto* slot = a_this->itemSlot.equipSlot;
			const RE::FormID hand = slot ? slot->GetFormID() : 0;
			bool refuse = false;
			if (hand == kBothHandsSlot) {
				refuse = true;  // a two-handed cast would take the shield or the blade away
			} else if ((mask & kSpellRightOnly) != 0 && hand == kLeftHandSlot) {
				refuse = true;
			} else if ((mask & kSpellLeftOnly) != 0 && hand == kRightHandSlot) {
				refuse = true;
			}
			if (!refuse) {
				return true;
			}
			// (review) only while the other hand holds its piece: a Paladin with no shield on, or a Spellsword with no weapon in the
			// right hand, casts with either hand rather than fight with an empty one
			if ((mask & kSpellRightOnly) != 0) {
				const auto* left = a_actor->GetEquippedObject(true);
				if (!left || !left->Is(RE::FormType::Armor)) {
					return true;
				}
			} else {
				// (review) a one-hander only: with a two-handed weapon or a bow, a spell in the left would take it off
				const auto* right = a_actor->GetEquippedObject(false);
				const auto* blade = right ? right->As<RE::TESObjectWEAP>() : nullptr;
				if (!blade || !(blade->IsOneHandedSword() || blade->IsOneHandedDagger() || blade->IsOneHandedAxe() || blade->IsOneHandedMace())) {
					return true;
				}
			}
			const auto key = (static_cast<std::uint64_t>(a_actor->GetFormID()) << 32) | spell->GetFormID();
			const auto hkey = key * 4 + (hand == kLeftHandSlot ? 1 : (hand == kRightHandSlot ? 2 : 3));
			bool first = false;
			{
				std::scoped_lock l{ g_lock };
				first = g_handLogged.insert(hkey).second;
			}
			if (first) {
				spdlog::info("hands: {:08X} won't cast {:08X} {} in the {} hand (the other hand keeps its {})", a_actor->GetFormID(), spell->GetFormID(), spell->GetName(),
					hand == kLeftHandSlot ? "left" : (hand == kRightHandSlot ? "right" : "both"), (mask & kSpellRightOnly) != 0 ? "shield" : "weapon");
			}
			return false;
		}

		// (2.14.4) a Restoration heal that flies or lands on a spot (aimed, target location) heals whoever it reaches, an enemy
		// in the way too. Attacks, self heals and heals on one chosen actor (FAE's Healing Hands) are not this
		bool StrayHeal(const RE::SpellItem* a_spell)
		{
			if (a_spell->IsHostile()) {
				return false;
			}
			const auto delivery = a_spell->GetDelivery();
			return delivery == RE::MagicSystem::Delivery::kAimed || delivery == RE::MagicSystem::Delivery::kTargetLocation;
		}

		// true: the role may cast it (or it isn't a spell this filter looks at)
		bool Allowed(RE::Actor* a_actor, RE::TESForm* a_item)
		{
			if (!a_actor || !a_item) {
				return true;
			}
			std::int32_t mask = -1;
			{
				std::scoped_lock l{ g_lock };
				const auto it = g_masks.find(a_actor->GetFormID());
				if (it == g_masks.end()) {
					return true;
				}
				mask = it->second;
			}
			auto* spell = a_item->As<RE::SpellItem>();
			if (!spell || spell->GetSpellType() != RE::MagicSystem::SpellType::kSpell || FromFAE(spell)) {
				return true;
			}
			const auto bit = SchoolBit(spell->GetAssociatedSkill());
			if (bit == 0) {
				return true;  // no school (a mod's odd spell): never held back
			}
			if ((mask & bit) != 0) {
				// (2.14.4, the author 05/12: "a curandeira pode usar sim magias ofensivas em inimigos, não pode é lançar magias
				// de cura em inimigos") the roles that heal (Healer, Paladin: bit 64) leave a heal that could reach an enemy
				if (bit != kRestoration || (mask & kBestHeal) == 0 || !StrayHeal(spell)) {
					return true;
				}
				const auto hkey = (static_cast<std::uint64_t>(a_actor->GetFormID()) << 32) | spell->GetFormID();
				bool hfirst = false;
				{
					std::scoped_lock l{ g_lock };
					hfirst = g_logged.insert(hkey).second;
				}
				if (hfirst) {
					spdlog::info("spells by role: {:08X} won't cast {:08X} {} (a heal that could reach an enemy)", a_actor->GetFormID(), spell->GetFormID(), spell->GetName());
				}
				return false;
			}
			if (bit == kAlteration && (mask & kArmorOnly) != 0 && IsArmorSpell(spell)) {
				return true;
			}
			// (review 2.14) each refusal once in the log, to check in game that the filter acts
			const auto key = (static_cast<std::uint64_t>(a_actor->GetFormID()) << 32) | spell->GetFormID();
			bool first = false;
			{
				std::scoped_lock l{ g_lock };
				first = g_logged.insert(key).second;
			}
			if (first) {
				spdlog::info("spells by role: {:08X} won't cast {:08X} {} (mask {})", a_actor->GetFormID(), spell->GetFormID(), spell->GetName(), mask);
			}
			return false;
		}

		// (2.14, the author 02/12: "invocador tinha o problema de usar invocações após invocações e uma seguinte cancelar a
		// anterior") a follower FAE tells about casts a summon or raises the dead only while their summons alive are under the
		// game's limit (1, 2 with Twin Souls): a new one would only send away the one already fighting
		bool SummonRoom(RE::Actor* a_actor)
		{
			if (!a_actor) {
				return true;
			}
			{
				std::scoped_lock l{ g_lock };
				if (!g_masks.contains(a_actor->GetFormID())) {
					return true;
				}
			}
			auto* process = a_actor->GetActorRuntimeData().currentProcess;
			auto* mh = process ? process->middleHigh : nullptr;
			if (!mh) {
				return true;
			}
			std::uint32_t alive = 0;
			for (const auto& data : mh->commandedActors) {
				auto summon = data.commandedActor.get();
				if (!summon || summon->IsDead()) {
					continue;
				}
				++alive;
			}
			// (2.18, FAI note 11/12) the FAI's own summons come with an extra slot of their own (a perk while its marker spell
			// runs on the follower, one marker per summon: FollowerAutoInstinct.esp 0x86F, and 0x87F for the second wolf).
			// Counted by the markers, not by the summon's spell: FAI's top summon is the game's own Dawnguard spell
			static auto* dh = RE::TESDataHandler::GetSingleton();
			static RE::SpellItem* faiMark = dh->LookupForm<RE::SpellItem>(0x86F, "FollowerAutoInstinct.esp"sv);
			static RE::SpellItem* faiMark2 = dh->LookupForm<RE::SpellItem>(0x87F, "FollowerAutoInstinct.esp"sv);
			static RE::BGSPerk* faiPerk = dh->LookupForm<RE::BGSPerk>(0x870, "FollowerAutoInstinct.esp"sv);  // the slot the markers give
			if ((faiMark || faiMark2) && faiPerk && alive > 0 && a_actor->HasPerk(faiPerk)) {
				std::uint32_t marks = 0;
				if (auto* effects = a_actor->AsMagicTarget()->GetActiveEffectList()) {
					std::unordered_set<const RE::MagicItem*> seen;  // one per marker spell, however many effects it has
					for (const auto* ae : *effects) {
						if (ae && ae->spell && (ae->spell == faiMark || ae->spell == faiMark2) && ae->flags.none(RE::ActiveEffect::Flag::kInactive) && ae->flags.none(RE::ActiveEffect::Flag::kDispelled) && seen.insert(ae->spell).second) {
							++marks;
						}
					}
				}
				alive = alive > marks ? alive - marks : 0;
			}
			// (review 2.14) by its FormID (Skyrim.esm 000D5F1C): the game keeps no editor IDs for perks
			static RE::BGSPerk* twinSouls = RE::TESDataHandler::GetSingleton()->LookupForm<RE::BGSPerk>(0x0D5F1C, "Skyrim.esm"sv);
			const std::uint32_t limit = twinSouls && a_actor->HasPerk(twinSouls) ? 2 : 1;
			if (alive < limit) {
				return true;
			}
			// once per actor and summon count in the log
			const auto key = (static_cast<std::uint64_t>(a_actor->GetFormID()) << 32) | (0xFFFFFF00u + alive);
			bool       first = false;
			{
				std::scoped_lock l{ g_lock };
				first = g_logged.insert(key).second;
			}
			if (first) {
				spdlog::info("summon cap: {:08X} {} keeps their {} summon(s) (limit {}): no new one", a_actor->GetFormID(), a_actor->GetName(), alive, limit);
			}
			return false;
		}

		// ---------------------------------------------------------------- (2.16) spells the AI would waste
		//
		// How the game's AI treats these, checked here only for the followers FAE looks after:
		// - a self cast whose effect dispels by keyword puts out an effect already running on the caster (two cloaks put each
		//   other out, and the follower recasts them in turn): held back while the other runs;
		// - every hostile effect spares the target by its own conditions (a paralysis on an automaton, a drain on the undead):
		//   the cast would do nothing;
		// - a spell FAE made the follower forget in this session: the combat list was made at the fight's start.

		std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>> g_forgotten;  // actor -> spells forgotten since the load
		std::unordered_set<std::uint64_t>                              g_heldLogged;  // (actor, spell) held back, once each in the log

		bool Told(RE::Actor* a_actor)
		{
			std::scoped_lock l{ g_lock };
			return a_actor && g_masks.contains(a_actor->GetFormID());
		}

		void LogHeldOnce(RE::Actor* a_actor, RE::TESForm* a_item, std::uint32_t a_why, const char* a_text)
		{
			const auto key = (static_cast<std::uint64_t>(a_actor->GetFormID()) << 32) | (a_item->GetFormID() ^ (a_why << 28));
			bool       first = false;
			{
				std::scoped_lock l{ g_lock };
				first = g_heldLogged.insert(key).second;
			}
			if (first) {
				spdlog::info("held back: {:08X} won't cast {} ({})", a_actor->GetFormID(), a_item->GetName(), a_text);
			}
		}

		// the effect running on the actor that casting a_magic on themself would put out, or null
		const RE::EffectSetting* WouldDispel(RE::Actor* a_actor, RE::MagicItem* a_magic)
		{
			if (a_magic->GetDelivery() != RE::MagicSystem::Delivery::kSelf) {
				return nullptr;
			}
			std::vector<const RE::BGSKeyword*> dispels;
			for (const auto* eff : a_magic->effects) {
				const auto* mgef = eff ? eff->baseEffect : nullptr;
				if (!mgef || !mgef->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kDispelWithKeywords)) {
					continue;
				}
				for (std::uint32_t k = 0; k < mgef->numKeywords; ++k) {
					if (mgef->keywords[k]) {
						dispels.push_back(mgef->keywords[k]);
					}
				}
			}
			if (dispels.empty()) {
				return nullptr;
			}
			auto* target = a_actor->AsMagicTarget();
			if (!target) {
				return nullptr;
			}
			// the game's own walk (combat AI threads run beside the main thread, which adds and ends effects); only plain
			// data leaves the callback
			const RE::EffectSetting* found = nullptr;
			target->VisitActiveEffects([&](RE::ActiveEffect* a_active) {
				if (!a_active || a_active->spell == a_magic || !a_active->effect || !a_active->effect->baseEffect) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				if (a_active->flags.any(RE::ActiveEffect::Flag::kInactive, RE::ActiveEffect::Flag::kDispelled)) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				const auto* base = a_active->effect->baseEffect;
				for (const auto* kw : dispels) {
					if (base->HasKeyword(kw)) {
						found = base;
						return RE::BSContainer::ForEachResult::kStop;
					}
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return found;
		}


		// true: every hostile effect's conditions spare the target (asked as the game asks when it lands: the target as the
		// subject, the caster as the target; the spell's own entry and the effect record both)
		bool SparedByConditions(RE::MagicItem* a_magic, RE::Actor* a_caster, RE::Actor* a_target)
		{
			bool anyHostile = false;
			for (auto* eff : a_magic->effects) {
				auto* mgef = eff ? eff->baseEffect : nullptr;
				if (!mgef || !mgef->IsHostile()) {
					continue;
				}
				anyHostile = true;
				const bool entry = !eff->conditions.head || eff->conditions.IsTrue(a_target, a_caster);
				const bool record = !mgef->conditions.head || mgef->conditions.IsTrue(a_target, a_caster);
				if (entry && record) {
					return false;
				}
			}
			return anyHostile;
		}

		// false: a spell of the follower's FAE knows the cast would waste (the reasons above)
		bool WorthCasting(RE::Actor* a_actor, RE::CombatController* a_controller, RE::TESForm* a_item)
		{
			auto* magic = a_item ? a_item->As<RE::MagicItem>() : nullptr;
			if (!a_actor || !magic || !Told(a_actor)) {
				return true;
			}
			if (const auto* spell = a_item->As<RE::SpellItem>(); spell && spell->GetSpellType() == RE::MagicSystem::SpellType::kSpell) {
				std::scoped_lock l{ g_lock };
				const auto it = g_forgotten.find(a_actor->GetFormID());
				if (it != g_forgotten.end() && it->second.contains(spell->GetFormID())) {
					return false;  // logged when it was forgotten
				}
			}
			// (2.17.1, the author 16/12: "reservar metade da magia para ofencisva e a outra para cura"; "o foco de uso de magias
			// deve ser curas, e depois apenas dano. No paladino deve ser ao contrario") an attack spell only in its half of the
			// magicka: the Paladin attacks while above half (the rest is for FAE's heals), the Healer only once at or below half
			if (const auto* spell = a_item->As<RE::SpellItem>(); spell && spell->GetSpellType() == RE::MagicSystem::SpellType::kSpell && spell->IsHostile() && !FromFAE(spell)) {
				std::int32_t mask = 0;
				{
					std::scoped_lock l{ g_lock };
					const auto it = g_masks.find(a_actor->GetFormID());
					mask = it != g_masks.end() ? it->second : 0;
				}
				if (mask > 0 && (mask & (kAttackHigh | kAttackLow)) != 0) {
					auto*       av = a_actor->AsActorValueOwner();
					const float max = av->GetPermanentActorValue(RE::ActorValue::kMagicka) +
					                  a_actor->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, RE::ActorValue::kMagicka);
					const float cur = av->GetActorValue(RE::ActorValue::kMagicka);
					if (max > 0.0f) {
						const bool high = cur > max * 0.5f;
						if ((mask & kAttackHigh) != 0 && !high) {
							LogHeldOnce(a_actor, a_item, 3, "half the magicka is kept for the heals");
							return false;
						}
						if ((mask & kAttackLow) != 0 && high) {
							LogHeldOnce(a_actor, a_item, 4, "heals first: attacks only under half the magicka");
							return false;
						}
					}
				}
			}
			if (const auto* running = WouldDispel(a_actor, magic)) {
				LogHeldOnce(a_actor, a_item, 1, running->GetFullName());
				return false;
			}
			auto target = a_controller->targetHandle.get();
			if (target && SparedByConditions(magic, a_actor, target.get())) {
				LogHeldOnce(a_actor, a_item, 2, "the target is immune to it");
				return false;
			}
			return true;
		}

		// one original per vtable (the slot may differ between the spell kinds)
		template <std::size_t N>
		struct CheckShouldEquip
		{
			static bool thunk(RE::CombatInventoryItem* a_this, RE::CombatController* a_controller)
			{
				if (!func(a_this, a_controller)) {
					return false;
				}
				if (!a_controller) {
					return true;
				}
				auto attacker = a_controller->attackerHandle.get();
				if (!Allowed(attacker.get(), a_this->item)) {
					return false;
				}
				if (!HandAllowed(attacker.get(), a_this) || !BoundAllowed(attacker.get(), a_this->item)) {
					return false;
				}
				if (!WorthCasting(attacker.get(), a_controller, a_this->item)) {
					return false;
				}
				if constexpr (N == 8 || N == 12) {
					return SummonRoom(attacker.get());  // (the author 02/12) never a summon over a summon still alive
				}
				return true;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <std::size_t N>
		void HookOne(const std::array<REL::VariantID, 1>& a_vtable)
		{
			REL::Relocation<std::uintptr_t> vtbl{ a_vtable[0] };
			CheckShouldEquip<N>::func = vtbl.write_vfunc(0x0F, CheckShouldEquip<N>::thunk);
		}

		// ---------------------------------------------------------------- (item 6) the Archer's sword only with no ammo

		// true: the melee weapon may be drawn (the actor isn't an Archer FAE told about, or has no ammo for their bow)
		bool MeleeAllowed(RE::Actor* a_actor)
		{
			if (!a_actor || !g_anyArcher.load(std::memory_order_relaxed)) {
				return true;
			}
			std::scoped_lock l{ g_lock };
			const auto it = g_archers.find(a_actor->GetFormID());
			return it == g_archers.end() || it->second == 0;
		}

		template <std::size_t N>
		struct MeleeCheck
		{
			static bool thunk(RE::CombatInventoryItem* a_this, RE::CombatController* a_controller)
			{
				if (!func(a_this, a_controller)) {
					return false;
				}
				if (!a_controller) {
					return true;
				}
				auto attacker = a_controller->attackerHandle.get();
				return MeleeAllowed(attacker.get());
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <std::size_t N>
		void HookMelee(const std::array<REL::VariantID, 1>& a_vtable)
		{
			REL::Relocation<std::uintptr_t> vtbl{ a_vtable[0] };
			MeleeCheck<N>::func = vtbl.write_vfunc(0x0F, MeleeCheck<N>::thunk);
		}

		// ---------------------------------------------------------------- (item 7) the Healer's strongest heal

		// the health a spell gives back (restore health on self or another), 0 for anything else
		float HealAmount(const RE::SpellItem* a_spell)
		{
			float best = 0.0f;
			for (const auto* eff : a_spell->effects) {
				const auto* mgef = eff ? eff->baseEffect : nullptr;
				if (!mgef || mgef->IsDetrimental() || mgef->data.primaryAV != RE::ActorValue::kHealth) {
					continue;
				}
				// (2.16) a peak value modifier (Fortify Health) raises the maximum, it heals nothing: before, it counted as a big heal
				if (mgef->GetArchetype() != RE::EffectArchetypes::ArchetypeID::kValueModifier) {
					continue;
				}
				const float dur = eff->effectItem.duration > 0 ? static_cast<float>(eff->effectItem.duration) : 1.0f;
				best = (std::max)(best, eff->effectItem.magnitude * dur);
			}
			return best;
		}

		// the strength of a spell for one kind of boost (0: nothing to weigh)
		float DamageAgainst(const RE::SpellItem* a_spell, RE::Actor* a_target)
		{
			float best = 0.0f;
			for (const auto* eff : a_spell->effects) {
				const auto* mgef = eff ? eff->baseEffect : nullptr;
				if (!mgef || !mgef->IsDetrimental() || mgef->data.primaryAV != RE::ActorValue::kHealth) {
					continue;
				}
				// (2.16) a concentration spell counts 3 s, as the game counts it; before, 1 s
				const float dur = eff->effectItem.duration > 0 ? static_cast<float>(eff->effectItem.duration) :
				                  (a_spell->GetCastingType() == RE::MagicSystem::CastingType::kConcentration ? 3.0f : 1.0f);
				float dmg = eff->effectItem.magnitude * dur;
				if (a_target && mgef->data.resistVariable != RE::ActorValue::kNone) {
					// the target's resistance to this element: a weakness (below 0) makes it count more
					const float resist = std::clamp(a_target->AsActorValueOwner()->GetActorValue(mgef->data.resistVariable), -100.0f, 85.0f);
					dmg *= 1.0f - resist / 100.0f;
				}
				best = (std::max)(best, dmg);
			}
			return best;
		}

		float ValueOf(const RE::SpellItem* a_spell, RE::ActorValue a_av)
		{
			float best = 0.0f;
			for (const auto* eff : a_spell->effects) {
				const auto* mgef = eff ? eff->baseEffect : nullptr;
				if (mgef && !mgef->IsDetrimental() && mgef->data.primaryAV == a_av) {
					best = (std::max)(best, eff->effectItem.magnitude);
				}
			}
			return best;
		}

		enum class Boost
		{
			kDamage,
			kSummon,
			kArmor,
			kWard
		};

		template <std::size_t N, Boost K>
		struct BestScore
		{
			static float thunk(RE::CombatInventoryItem* a_this, RE::CombatController* a_controller)
			{
				const float score = func(a_this, a_controller);
				if (!a_controller || !a_this->item || score <= 0.0f) {
					return score;
				}
				auto  attacker = a_controller->attackerHandle.get();
				auto* actor = attacker.get();
				if (!actor) {
					return score;
				}
				std::int32_t want = 0;
				switch (K) {
				case Boost::kDamage:
					want = kBestDamage;
					break;
				case Boost::kSummon:
					want = kBestSummon;
					break;
				case Boost::kArmor:
					want = kBestArmor;
					break;
				case Boost::kWard:
					want = kBestWard;
					break;
				}
				{
					std::scoped_lock l{ g_lock };
					const auto it = g_masks.find(actor->GetFormID());
					if (it == g_masks.end() || (it->second & want) == 0) {
						return score;
					}
				}
				auto* spell = a_this->item->As<RE::SpellItem>();
				if (!spell) {
					return score;
				}
				float weight = 1.0f;
				float power = 0.0f;
				switch (K) {
				case Boost::kDamage:
					{
						auto target = a_controller->targetHandle.get();
						power = DamageAgainst(spell, target.get());
						// (2.16) the strongest spell is wanted less as the magicka runs out: with less than three casts of it left
						// the boost shrinks, and a cheaper spell takes over (before, the Mage spent everything on the dearest one)
						float      room = 1.0f;
						const auto cost = spell->CalculateMagickaCost(actor);
						if (cost > 0.0f) {
							const float left = actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kMagicka);
							room = std::clamp(left / (cost * 3.0f), 0.25f, 1.0f);
						}
						// (2.18) damage per second: a spell that takes long to charge hits less often. A 0.5 s charge counts as it
						// is, 1.5 s about half (a concentration spell already counts 3 s of damage, as the game does)
						float pace = 1.0f;
						if (spell->GetCastingType() != RE::MagicSystem::CastingType::kConcentration) {
							pace = std::clamp(1.0f / (0.5f + (std::max)(spell->data.chargeTime, 0.0f)), 0.4f, 1.2f);
						}
						weight += power / 30.0f * room * pace;
						break;
					}
				case Boost::kSummon:
					power = spell->CalculateMagickaCost(actor);
					weight += power / 100.0f;
					break;
				case Boost::kArmor:
					power = ValueOf(spell, RE::ActorValue::kDamageResist);
					weight += power / 40.0f;
					break;
				case Boost::kWard:
					power = ValueOf(spell, RE::ActorValue::kWardPower);
					weight += power / 40.0f;
					break;
				}
				if (power <= 0.0f) {
					return score;
				}
				const float boosted = score * weight;
				const auto  key = (static_cast<std::uint64_t>(actor->GetFormID()) << 32) | spell->GetFormID();
				bool        first = false;
				{
					std::scoped_lock l{ g_lock };
					first = g_healLogged.insert(key).second;
				}
				if (first) {
					spdlog::info("best spell: {:08X} weighs {} (power {:.0f}): score {:.2f} -> {:.2f}", actor->GetFormID(), spell->GetName(), power, score, boosted);
				}
				return boosted;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <std::size_t N, Boost K>
		void HookScore(const std::array<REL::VariantID, 1>& a_vtable)
		{
			REL::Relocation<std::uintptr_t> vtbl{ a_vtable[0] };
			BestScore<N, K>::func = vtbl.write_vfunc(0x0C, BestScore<N, K>::thunk);
		}

		struct RestoreScore
		{
			static float thunk(RE::CombatInventoryItem* a_this, RE::CombatController* a_controller)
			{
				const float score = func(a_this, a_controller);
				if (!a_controller || !a_this->item || score <= 0.0f) {
					return score;
				}
				auto  attacker = a_controller->attackerHandle.get();
				auto* actor = attacker.get();
				if (!actor) {
					return score;
				}
				{
					std::scoped_lock l{ g_lock };
					const auto it = g_masks.find(actor->GetFormID());
					if (it == g_masks.end() || (it->second & kBestHeal) == 0) {
						return score;
					}
				}
				auto* spell = a_this->item->As<RE::SpellItem>();
				if (!spell) {
					return score;
				}
				const float heal = HealAmount(spell);
				if (heal <= 0.0f) {
					return score;
				}
				const float boosted = score * (1.0f + heal / 25.0f);  // 25 health (Healing) doubles it, 100 makes it five times
				const auto  key = (static_cast<std::uint64_t>(actor->GetFormID()) << 32) | spell->GetFormID();
				bool        first = false;
				{
					std::scoped_lock l{ g_lock };
					first = g_healLogged.insert(key).second;
				}
				if (first) {
					spdlog::info("best heal: {:08X} weighs {} ({} health): score {:.2f} -> {:.2f}", actor->GetFormID(), spell->GetName(), heal, score, boosted);
				}
				return boosted;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// ---------------------------------------------------------------- helmet

		bool IsHelmet(const RE::TESObjectARMO* a_armor)
		{
			if (!a_armor) {
				return false;
			}
			using S = RE::BGSBipedObjectForm::BipedObjectSlot;
			// a hood that covers the body too (a robe) is never taken off: the body would be left bare
			if (a_armor->HasPartOf(S::kBody)) {
				return false;
			}
			if (!a_armor->HasPartOf(S::kHead) && !a_armor->HasPartOf(S::kHair)) {
				return false;
			}
			// (2.17, Nexus report on 2.16) a mod's wig or a wound bandage on the head slot, with no armor and no head-gear
			// keyword, stays on. Helmets, masks and hoods carry armor or the game's ArmorHelmet / ClothingHead
			// keyword (Skyrim.esm 0x6C0EE, 0x10CD11)
			if (a_armor->armorRating > 0) {
				return true;
			}
			static RE::BGSKeyword* kwHelmet = RE::TESForm::LookupByID<RE::BGSKeyword>(0x0006C0EE);
			static RE::BGSKeyword* kwHood = RE::TESForm::LookupByID<RE::BGSKeyword>(0x0010CD11);
			return (kwHelmet && a_armor->HasKeyword(kwHelmet)) || (kwHood && a_armor->HasKeyword(kwHood));
		}

		// (review 2.14) something worn that covers the body and the helmet's head or hair slot (a hooded robe): the
		// helmet would take it off and leave the body bare
		bool HoodOn(RE::Actor* a_actor, const RE::TESObjectARMO* a_helmet)
		{
			using S = RE::BGSBipedObjectForm::BipedObjectSlot;
			for (auto slot : { S::kHead, S::kHair }) {
				if (!a_helmet->HasPartOf(slot)) {
					continue;
				}
				auto* worn = a_actor->GetWornArmor(slot);
				if (worn && worn != a_helmet && worn->HasPartOf(S::kBody)) {
					return true;
				}
			}
			return false;
		}

		void Changed(RE::Actor* a_actor)
		{
			SKSE::ModCallbackEvent ev{ "FAE_HelmetChanged"sv, ""sv, 0.0f, a_actor };
			if (auto* src = SKSE::GetModCallbackEventSource()) {
				src->SendEvent(std::addressof(ev));
			}
		}

		// on the game's thread (a task): the helmet off and into the bag, remembered
		void StowNow(RE::FormID a_actorID)
		{
			auto* actor = RE::TESForm::LookupByID<RE::Actor>(a_actorID);
			if (!actor || actor->IsDead() || actor->IsInCombat()) {
				return;
			}
			{
				std::scoped_lock l{ g_lock };
				if (!g_helmets || !g_watch.contains(a_actorID)) {
					return;
				}
			}
			using S = RE::BGSBipedObjectForm::BipedObjectSlot;
			auto* helmet = actor->GetWornArmor(S::kHead);
			if (!IsHelmet(helmet)) {
				helmet = actor->GetWornArmor(S::kHair);
			}
			if (!IsHelmet(helmet)) {
				return;
			}
			RE::ActorEquipManager::GetSingleton()->UnequipObject(actor, helmet, nullptr, 1, nullptr, true, false, false);
			spdlog::info("helmet: {} puts {} in the bag (out of a fight)", actor->GetName(), helmet->GetName());
			{
				std::scoped_lock l{ g_lock };
				g_watch[a_actorID] = helmet->GetFormID();
			}
			Changed(actor);
		}

		bool HasItem(RE::Actor* a_actor, RE::TESBoundObject* a_item)
		{
			auto counts = a_actor->GetInventoryCounts([a_item](RE::TESBoundObject& a_obj) { return std::addressof(a_obj) == a_item; });
			const auto it = counts.find(a_item);
			return it != counts.end() && it->second > 0;
		}

		// on the game's thread: the stowed helmet back on (a fight, the option off, the follower no longer watched)
		void WearNow(RE::FormID a_actorID, RE::FormID a_helmetID, bool a_forget)
		{
			auto* actor = RE::TESForm::LookupByID<RE::Actor>(a_actorID);
			auto* helmet = RE::TESForm::LookupByID<RE::TESObjectARMO>(a_helmetID);
			if (actor && helmet && !actor->IsDead() && HasItem(actor, helmet) && !HoodOn(actor, helmet)) {
				RE::ActorEquipManager::GetSingleton()->EquipObject(actor, helmet, nullptr, 1, nullptr, true, false, false);
				spdlog::info("helmet: {} puts {} back on", actor->GetName(), helmet->GetName());
			}
			{
				std::scoped_lock l{ g_lock };
				if (a_forget) {
					g_watch.erase(a_actorID);
				} else if (g_watch.contains(a_actorID)) {
					g_watch[a_actorID] = 0;
				}
			}
			if (actor) {
				Changed(actor);
			}
		}

		std::int32_t Gen()
		{
			std::scoped_lock l{ g_lock };
			return g_gen;
		}

		// (review 2.14) a task queued before another save loaded never touches the new one
		void QueueStow(RE::FormID a_actorID)
		{
			if (auto* tasks = SKSE::GetTaskInterface()) {
				const auto gen = Gen();
				tasks->AddTask([a_actorID, gen]() {
					if (gen == Gen()) {
						StowNow(a_actorID);
					}
				});
			}
		}

		void QueueWear(RE::FormID a_actorID, RE::FormID a_helmetID, bool a_forget)
		{
			if (auto* tasks = SKSE::GetTaskInterface()) {
				const auto gen = Gen();
				tasks->AddTask([a_actorID, a_helmetID, a_forget, gen]() {
					if (gen == Gen()) {
						WearNow(a_actorID, a_helmetID, a_forget);
					}
				});
			}
		}

		class Sinks :
			public RE::BSTEventSink<RE::TESCombatEvent>,
			public RE::BSTEventSink<RE::TESEquipEvent>,
			public RE::BSTEventSink<RE::TESSpellCastEvent>,
			public RE::BSTEventSink<RE::TESHitEvent>
		{
		public:
			static Sinks* Get()
			{
				static Sinks sinks;
				return std::addressof(sinks);
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESCombatEvent* a_event, RE::BSTEventSource<RE::TESCombatEvent>*) override
			{
				if (!a_event || !a_event->actor) {
					return RE::BSEventNotifyControl::kContinue;
				}
				const auto id = a_event->actor->GetFormID();
				RE::FormID helmet = 0;
				{
					std::scoped_lock l{ g_lock };
					if (!g_helmets) {
						return RE::BSEventNotifyControl::kContinue;
					}
					const auto it = g_watch.find(id);
					if (it == g_watch.end()) {
						return RE::BSEventNotifyControl::kContinue;
					}
					helmet = it->second;
				}
				if (a_event->newState.get() == RE::ACTOR_COMBAT_STATE::kNone) {
					QueueStow(id);
				} else if (helmet != 0) {
					QueueWear(id, helmet, false);
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			// (2.19) a hit dealt or taken by a member, counted for the skill it trains (bound weapons count as weapons)
			RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* a_event, RE::BSTEventSource<RE::TESHitEvent>*) override
			{
				if (!a_event) {
					return RE::BSEventNotifyControl::kContinue;
				}
				const auto causeID = a_event->cause ? a_event->cause->GetFormID() : 0;
				const auto targetID = a_event->target ? a_event->target->GetFormID() : 0;
				bool byMember = false;
				bool onMember = false;
				{
					std::scoped_lock l{ g_lock };
					byMember = causeID != 0 && g_members.contains(causeID);
					onMember = targetID != 0 && g_members.contains(targetID);
				}
				if (!byMember && !onMember) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto add = [](RE::FormID a_id, std::uint64_t a_kind) {
					std::scoped_lock l{ g_lock };
					auto& n = g_hits[(static_cast<std::uint64_t>(a_id) << 3) | a_kind];
					if (n < 1000) {
						++n;
					}
				};
				// (review) a physical blow only: a weapon or an arrow; spells, poison and traps train no weapon or armor
				const auto* weap = RE::TESForm::LookupByID<RE::TESObjectWEAP>(a_event->source);
				const bool  bash = a_event->flags.any(RE::TESHitEvent::Flag::kBashAttack);
				if (byMember && causeID != targetID && bash) {
					add(causeID, 3);  // (review) a bash trains Block, as the player's does
				} else if (byMember && causeID != targetID) {
					if (weap) {
						if (weap->IsOneHandedSword() || weap->IsOneHandedDagger() || weap->IsOneHandedAxe() || weap->IsOneHandedMace()) {
							add(causeID, 0);
						} else if (weap->IsTwoHandedSword() || weap->IsTwoHandedAxe()) {
							add(causeID, 1);
						} else if (weap->IsBow() || weap->IsCrossbow()) {
							add(causeID, 2);
						}
						if (a_event->flags.any(RE::TESHitEvent::Flag::kSneakAttack)) {
							add(causeID, 5);
						}
					}
				}
				if (onMember && causeID != targetID && weap) {
					add(targetID, a_event->flags.any(RE::TESHitEvent::Flag::kHitBlocked) ? 3 : 4);
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			// (2.19) a spell a member cast, counted for the skill it trains. FAE's own spells (scripted heals already count)
			// and powers, scrolls or staffs (not a spell of the actor's) are left out
			RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* a_event, RE::BSTEventSource<RE::TESSpellCastEvent>*) override
			{
				if (!a_event || !a_event->object) {
					return RE::BSEventNotifyControl::kContinue;
				}
				if (auto* caster = a_event->object->As<RE::Actor>()) {
					fae::realcast::OnCastEvent(caster, a_event->spell);  // (2.19) a shown heal of ours left the hand
				}
				const auto id = a_event->object->GetFormID();
				{
					std::scoped_lock l{ g_lock };
					if (!g_members.contains(id)) {
						return RE::BSEventNotifyControl::kContinue;
					}
				}
				const auto* spell = RE::TESForm::LookupByID<RE::SpellItem>(a_event->spell);
				if (!spell || spell->GetSpellType() != RE::MagicSystem::SpellType::kSpell || FromFAE(spell)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				std::uint64_t school = 0;
				switch (spell->GetAssociatedSkill()) {
				case RE::ActorValue::kDestruction:
					school = 0;
					break;
				case RE::ActorValue::kRestoration:
					school = 1;
					break;
				case RE::ActorValue::kConjuration:
					school = 2;
					break;
				case RE::ActorValue::kAlteration:
					school = 3;
					break;
				case RE::ActorValue::kIllusion:
					school = 4;
					break;
				default:
					return RE::BSEventNotifyControl::kContinue;
				}
				std::scoped_lock l{ g_lock };
				auto& n = g_casts[(static_cast<std::uint64_t>(id) << 3) | school];
				if (n < 1000) {
					++n;
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override
			{
				if (!a_event || !a_event->actor || !a_event->equipped) {
					return RE::BSEventNotifyControl::kContinue;
				}
				const auto id = a_event->actor->GetFormID();
				// (item 9) an armor piece or a weapon put on a member: the next tick looks at once, not 30 s later
				if (const auto* put = RE::TESForm::LookupByID(a_event->baseObject); put && (put->Is(RE::FormType::Armor) || put->Is(RE::FormType::Weapon))) {
					auto* who = a_event->actor->As<RE::Actor>();
					const bool teammate = who && !who->IsPlayerRef() && who->IsPlayerTeammate();
					bool       tell = false;
					{
						std::scoped_lock l{ g_lock };
						// (test 02/12: a bandit spawned by the console got the event) teammates only: a spawned actor can reuse the
						// FormID of a gone member still in g_track
						if (teammate) {
							g_swapped.insert(id);
							// (the author 02/12: "item 9 faça") Papyrus is told at once (FAE_Controller.OnEquipChangedNative),
							// out of a fight and at most every 5 s per member
							const auto now = std::chrono::steady_clock::now();
							auto&      last = g_told[id];
							if (who && !who->IsInCombat() && !who->IsDead() && now - last >= std::chrono::seconds(5)) {
								last = now;
								tell = true;
							}
						}
					}
					if (who && (teammate || tell)) {
						// (2.14.2) debug only: one line per piece put on a member was written and flushed on every equip
						spdlog::debug("equip: {:08X} {} put on {} ({}): {}", id, who->GetName(), put->GetName(), put->Is(RE::FormType::Weapon) ? "weapon" : "armor",
							tell ? "FAE told" : (who->IsInCombat() ? "in a fight: the tick looks after it" : "under 5 s since the last: the flag waits"));
					}
					if (tell) {
						const auto gen = Gen();
						SKSE::GetTaskInterface()->AddTask([id, gen]() {
							auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
							if (actor && gen == Gen()) {
								SKSE::ModCallbackEvent ev{ "FAE_EquipChanged"sv, ""sv, 0.0f, actor };
								if (auto* src = SKSE::GetModCallbackEventSource()) {
									src->SendEvent(std::addressof(ev));
								}
							}
						});
					}
				}
				{
					std::scoped_lock l{ g_lock };
					if (!g_helmets || !g_watch.contains(id)) {
						return RE::BSEventNotifyControl::kContinue;
					}
				}
				auto* armor = RE::TESForm::LookupByID<RE::TESObjectARMO>(a_event->baseObject);
				auto* actor = a_event->actor->As<RE::Actor>();
				if (IsHelmet(armor) && actor && !actor->IsInCombat()) {
					QueueStow(id);  // the game (or FAE) put a helmet on out of a fight: off again, and it is the one kept
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		// ---------------------------------------------------------------- Papyrus

		void SetRoleSpells(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_mask)
		{
			if (!a_actor) {
				return;
			}
			const auto id = a_actor->GetFormID();
			bool changed = false;
			{
				std::scoped_lock l{ g_lock };
				const auto it = g_masks.find(id);
				const std::int32_t was = it != g_masks.end() ? it->second : -1;
				changed = was != (a_mask < 0 ? -1 : a_mask);
				g_members.insert(id);
				if (a_mask < 0) {
					g_masks.erase(id);
				} else {
					g_masks[id] = a_mask;
				}
			}
			if (changed) {
				spdlog::info("spells by role: {:08X} {} mask {}", id, a_actor->GetName(), a_mask);
			}
		}

		void ClearRoleSpells(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			g_masks.clear();
			g_members.clear();  // (item 11) told again right after
			g_archers.clear();
			g_anyArcher = false;
		}

		// (item 6) an Archer with (1) or without (0) ammo for their bow; -1: not an Archer (no melee check)
		void SetArcherAmmo(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_state)
		{
			if (!a_actor) {
				return;
			}
			const auto id = a_actor->GetFormID();
			bool       changed = false;
			{
				std::scoped_lock l{ g_lock };
				const auto it = g_archers.find(id);
				const std::int32_t was = it != g_archers.end() ? it->second : -1;
				changed = was != a_state;
				if (a_state < 0) {
					g_archers.erase(id);
				} else {
					g_archers[id] = a_state;
				}
				g_anyArcher = !g_archers.empty();
			}
			if (changed) {
				spdlog::info("Archer: {:08X} {} ammo state {}", id, a_actor->GetName(), a_state);
			}
		}

		void HelmetMode(RE::StaticFunctionTag*, bool a_on)
		{
			std::vector<std::pair<RE::FormID, RE::FormID>> back;
			{
				std::scoped_lock l{ g_lock };
				if (g_helmets == a_on) {
					return;
				}
				g_helmets = a_on;
				if (!a_on) {
					for (const auto& [actor, helmet] : g_watch) {
						if (helmet != 0) {
							back.emplace_back(actor, helmet);
						}
					}
				}
			}
			for (const auto& [actor, helmet] : back) {
				QueueWear(actor, helmet, false);
			}
			if (a_on) {
				std::vector<std::pair<RE::FormID, RE::FormID>> ids;
				{
					std::scoped_lock l{ g_lock };
					for (const auto& [actor, helmet] : g_watch) {
						ids.emplace_back(actor, helmet);
					}
				}
				for (const auto& [id, helmet] : ids) {
					auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
					if (actor && actor->IsInCombat()) {
						if (helmet != 0) {
							QueueWear(id, helmet, false);  // (review 2.14) loaded mid-fight: no combat start will come
						}
					} else {
						QueueStow(id);
					}
				}
			}
		}

		// a member to watch (a_on) with the helmet the save says is stowed, or no longer watched (the helmet back on)
		void HelmetWatch(RE::StaticFunctionTag*, RE::Actor* a_actor, bool a_on, RE::TESForm* a_stowed)
		{
			if (!a_actor) {
				return;
			}
			const auto id = a_actor->GetFormID();
			RE::FormID was = 0;
			bool       on = false;
			{
				std::scoped_lock l{ g_lock };
				const auto it = g_watch.find(id);
				if (it != g_watch.end()) {
					was = it->second;
				}
				if (a_on) {
					g_watch[id] = a_stowed ? a_stowed->GetFormID() : was;
				}
				on = g_helmets;
			}
			if (!a_on) {
				if (was != 0) {
					QueueWear(id, was, true);
				} else {
					std::scoped_lock l{ g_lock };
					g_watch.erase(id);
				}
			} else if (on) {
				QueueStow(id);
			}
		}

		// at each load, before Papyrus tells the DLL the group again: nothing watched (no helmet put back on: the save's state stays)
		void HelmetClear(RE::StaticFunctionTag*)
		{
			std::scoped_lock l{ g_lock };
			g_watch.clear();
			g_helmets = false;
		}

		// (review 2.14) how many times the DLL was cleared (another save, a new game): Papyrus tells it everything again when
		// this changed since its last full sync (a new game's message may come after the quest's OnInit)
		std::int32_t ResetCount(RE::StaticFunctionTag*)
		{
			return Gen();
		}

		// (item 9) true once after an armor piece or a weapon was put on this member (by the game or by FAE). The first call
		// starts the watch; (review 2.14) a teammate is flagged before it too, so the outfit put back on right after a load
		// is seen at the first call
		bool TakeEquipChanged(RE::StaticFunctionTag*, RE::Actor* a_actor)
		{
			if (!a_actor) {
				return false;
			}
			const auto id = a_actor->GetFormID();
			std::scoped_lock l{ g_lock };
			g_track.insert(id);
			return g_swapped.erase(id) > 0;
		}

		// (item 10) the game's own combat: 1 a combat group of the player or of a member (a teammate FAE asked about) still
		// knows a living enemy it hasn't lost; 0 the groups there know none; -1 none of them is in a combat group (Papyrus
		// keeps its own rule)
		std::int32_t FoesKnown(RE::StaticFunctionTag*)
		{
			std::vector<RE::FormID> ids;
			{
				std::scoped_lock l{ g_lock };
				ids.reserve(g_track.size() + 1);
				ids.push_back(0x14);
				for (const auto id : g_track) {
					ids.push_back(id);
				}
			}
			std::int32_t answer = -1;
			std::unordered_set<RE::CombatGroup*> seen;
			for (const auto id : ids) {
				auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
				if (!actor || actor->IsDead() || !actor->Is3DLoaded() || actor->IsDisabled()) {
					continue;
				}
				if (id != 0x14 && !actor->IsPlayerTeammate()) {
					continue;  // (review 2.14) someone dismissed, fighting a fight of their own
				}
				auto* controller = actor->GetActorRuntimeData().combatController;
				auto* group = controller ? controller->combatGroup : nullptr;
				if (!group || !seen.insert(group).second) {
					continue;
				}
				answer = 0;
				RE::BSReadLockGuard guard{ group->lock };
				for (const auto& t : group->targets) {
					auto foe = t.targetHandle.get();
					if (foe && !foe->IsDead() && !t.flags.all(RE::CombatTarget::Flags::kTargetLost)) {
						return 1;
					}
				}
			}
			return answer;
		}

		// ---------------------------------------------------------------- (item 8) Item Equip Restrictor's keywords

		// (2.14) the rule of Item Equip Restrictor (powerofthree, Nexus 108665, read in its source 02/12): a keyword
		// "RestrictEquip:<filters>[:<debuff>]" on a piece lets on only an actor who matches one of the filters (',' between
		// them; '+' joins filters that must all match; '!' inverts one). Each keyword of the piece must pass. The debuff
		// only spares the player. Only with its DLL loaded: without it the keywords (Common Clothes Expansion's, for one)
		// do nothing in the game
		bool IerLoaded()
		{
			static const bool loaded = ::GetModuleHandleW(L"po3_ItemEquipRestrictor.dll") != nullptr;
			return loaded;
		}

		std::vector<std::string> Split(const std::string& a_text, char a_sep)
		{
			std::vector<std::string> parts;
			std::string               cur;
			for (const char ch : a_text) {
				if (ch == a_sep) {
					parts.push_back(cur);
					cur.clear();
				} else {
					cur.push_back(ch);
				}
			}
			parts.push_back(cur);
			return parts;
		}

		bool OnlyDigits(const std::string& a_text)
		{
			return !a_text.empty() && std::ranges::all_of(a_text, [](char c) { return c >= '0' && c <= '9'; });
		}

		// (review 2.14) a number never throws (from_chars): a bad one reads as "none"
		std::optional<float> NumberOrGlobal(const std::string& a_text)
		{
			if (OnlyDigits(a_text)) {
				float v = 0.0f;
				const auto [ptr, ec] = std::from_chars(a_text.data(), a_text.data() + a_text.size(), v);
				if (ec != std::errc{}) {
					return std::nullopt;
				}
				return v;
			}
			if (a_text.empty()) {
				return std::nullopt;
			}
			const auto* global = RE::TESForm::LookupByEditorID<RE::TESGlobal>(a_text);
			return global ? global->value : 0.0f;
		}

		bool KeywordOn(RE::BGSKeywordForm* a_form, const std::string& a_edid)
		{
			bool found = false;
			if (a_form) {
				a_form->ForEachKeyword([&](RE::BGSKeyword* a_kw) {
					const char* id = a_kw ? a_kw->GetFormEditorID() : nullptr;
					if (id && a_edid == id) {
						found = true;
						return RE::BSContainer::ForEachResult::kStop;
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
			}
			return found;
		}

		// (review 2.14) what the actor wears (the piece itself left out), read once per check, as IER does
		struct WornCache
		{
			RE::Actor*                       actor;
			RE::TESBoundObject*              piece;
			bool                             read = false;
			std::vector<RE::TESBoundObject*> items;

			const std::vector<RE::TESBoundObject*>& Get()
			{
				if (!read) {
					read = true;
					for (auto& [item, data] : actor->GetInventory()) {
						if (item && item != piece && data.first > 0 && data.second && data.second->IsWorn()) {
							items.push_back(item);
						}
					}
				}
				return items;
			}
		};

		// one filter, as IER reads it; an unknown name is a keyword of the actor, their race, what they wear or their effects
		bool FilterMatches(RE::Actor* a_actor, WornCache& a_worn, std::string a_filter)
		{
			bool invert = false;
			if (!a_filter.empty() && a_filter.front() == '!') {
				invert = true;
				a_filter.erase(0, 1);
			}
			auto*      npc = a_actor->GetActorBase();
			const bool female = npc && npc->GetSex() == RE::SEX::kFemale;
			bool       match = false;
			if (a_filter == "Male") {
				match = !female;
			} else if (a_filter == "Female") {
				match = female;
			} else if (a_filter == "Player") {
				match = a_actor->IsPlayerRef();
			} else if (a_filter == "NPC") {
				match = !a_actor->IsPlayerRef();
			} else if (a_filter == "Combat") {
				match = a_actor->IsInCombat();
			} else if (const auto open = a_filter.find('('); open != std::string::npos) {
				const auto close = a_filter.find(')', open);
				const auto name = a_filter.substr(0, open);
				const auto need = close == std::string::npos ? std::nullopt : NumberOrGlobal(a_filter.substr(open + 1, close - open - 1));
				if (!need) {
					match = false;  // (review 2.14) IER's own reading fails there too: the filter never matches
				} else if (name == "Level") {
					// IER compares whole levels (a global's value cut to a whole number)
					const auto level = static_cast<std::uint16_t>(std::clamp(*need, 0.0f, 65535.0f));
					match = npc && npc->GetLevel() >= level;
				} else if (auto* faction = RE::TESForm::LookupByEditorID<RE::TESFaction>(name)) {
					match = static_cast<float>(a_actor->GetFactionRank(faction, a_actor->IsPlayerRef())) >= *need;
				} else {
					RE::ActorValue av = RE::ActorValue::kNone;
					if (OnlyDigits(name)) {
						int index = -1;
						const auto [ptr, ec] = std::from_chars(name.data(), name.data() + name.size(), index);
						if (ec == std::errc{} && index >= 0 && index < static_cast<int>(RE::ActorValue::kTotal)) {
							av = static_cast<RE::ActorValue>(index);
						}
					} else {
						av = RE::ActorValueList::GetSingleton()->LookupActorValueByName(name.c_str());
					}
					match = av != RE::ActorValue::kNone ? a_actor->AsActorValueOwner()->GetActorValue(av) >= *need : *need <= 0.0f;
				}
			} else if (auto* form = RE::TESForm::LookupByEditorID(a_filter); form && !form->Is(RE::FormType::Keyword)) {
				switch (form->GetFormType()) {
				case RE::FormType::Faction:
					match = a_actor->IsInFaction(form->As<RE::TESFaction>());
					break;
				case RE::FormType::Perk:
					match = a_actor->HasPerk(form->As<RE::BGSPerk>());
					break;
				case RE::FormType::Race:
					match = a_actor->GetRace() == form;
					break;
				case RE::FormType::Spell:
					match = a_actor->HasSpell(form->As<RE::SpellItem>());
					break;
				case RE::FormType::MagicEffect:
					if (auto* effects = a_actor->AsMagicTarget()->GetActiveEffectList()) {
						for (const auto* ae : *effects) {
							if (ae && ae->effect && ae->effect->baseEffect == form && ae->flags.none(RE::ActiveEffect::Flag::kInactive) && ae->flags.none(RE::ActiveEffect::Flag::kDispelled)) {
								match = true;
								break;
							}
						}
					}
					break;
				case RE::FormType::Weapon:
				case RE::FormType::Armor:
				case RE::FormType::Ammo:
					match = std::ranges::find(a_worn.Get(), form) != a_worn.Get().end();
					break;
				default:
					break;
				}
			} else {
				match = KeywordOn(npc, a_filter) || KeywordOn(a_actor->GetRace(), a_filter);
				if (!match) {
					for (auto* item : a_worn.Get()) {
						if (KeywordOn(item->As<RE::BGSKeywordForm>(), a_filter)) {
							match = true;
							break;
						}
					}
				}
				if (!match) {
					if (auto* effects = a_actor->AsMagicTarget()->GetActiveEffectList()) {
						for (const auto* ae : *effects) {
							if (ae && ae->spell && ae->flags.none(RE::ActiveEffect::Flag::kInactive)) {
								auto* avEffect = ae->spell->GetAVEffect();
								if (KeywordOn(ae->spell, a_filter) || (avEffect && KeywordOn(avEffect, a_filter))) {
									match = true;
									break;
								}
							}
						}
					}
				}
			}
			return invert ? !match : match;
		}

		// (review 2.14) static data only, safe off the main thread: IER installed and a "RestrictEquip:" keyword on the piece
		bool HasRestrictKeyword(RE::TESForm* a_piece)
		{
			auto* kwForm = a_piece ? a_piece->As<RE::BGSKeywordForm>() : nullptr;
			if (!kwForm || !IerLoaded()) {
				return false;
			}
			bool found = false;
			kwForm->ForEachKeyword([&](RE::BGSKeyword* a_kw) {
				const char* id = a_kw ? a_kw->GetFormEditorID() : nullptr;
				if (id && std::string_view(id).starts_with("RestrictEquip:")) {
					found = true;
					return RE::BSContainer::ForEachResult::kStop;
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return found;
		}

		// the IER keyword the piece fails for this actor ("" when every one passes, or IER is not installed)
		std::string RestrictedBy(RE::Actor* a_actor, RE::TESBoundObject* a_piece)
		{
			auto* kwForm = a_piece ? a_piece->As<RE::BGSKeywordForm>() : nullptr;
			if (!a_actor || !kwForm || !IerLoaded()) {
				return {};
			}
			WornCache   worn{ a_actor, a_piece };
			std::string failed;
			kwForm->ForEachKeyword([&](RE::BGSKeyword* a_kw) {
				const char* id = a_kw ? a_kw->GetFormEditorID() : nullptr;
				const std::string edid = id ? id : "";
				if (!edid.starts_with("RestrictEquip:")) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				const auto parts = Split(edid, ':');
				if (parts.size() < 2 || parts[1].empty()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				bool any = false;
				for (const auto& option : Split(parts[1], ',')) {
					bool all = true;
					for (const auto& filter : Split(option, '+')) {
						if (!FilterMatches(a_actor, worn, filter)) {
							all = false;
							break;
						}
					}
					if (all) {
						any = true;
						break;
					}
				}
				if (!any) {
					failed = edid;
					return RE::BSContainer::ForEachResult::kStop;
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return failed;
		}

		// (item 8, review 2.14) cheap and from any thread: is there anything for EquipRestricted to check
		bool HasEquipRestriction(RE::StaticFunctionTag*, RE::TESForm* a_piece)
		{
			return HasRestrictKeyword(a_piece);
		}

		// (item 8) the IER keyword that would stop akActor from wearing akPiece, "" for none (or IER not installed)
		RE::BSFixedString EquipRestricted(RE::StaticFunctionTag*, RE::Actor* a_actor, RE::TESForm* a_piece)
		{
			auto* bound = a_piece ? a_piece->As<RE::TESBoundObject>() : nullptr;
			return RE::BSFixedString(RestrictedBy(a_actor, bound));
		}

		RE::TESForm* HelmetOf(RE::StaticFunctionTag*, RE::Actor* a_actor)
		{
			if (!a_actor) {
				return nullptr;
			}
			std::scoped_lock l{ g_lock };
			const auto it = g_watch.find(a_actor->GetFormID());
			return it != g_watch.end() && it->second != 0 ? RE::TESForm::LookupByID(it->second) : nullptr;
		}

		// (2.14.3) a follower bleeding out back on their feet: health alone does not end an essential teammate's bleedout
		// (they stay down until the fight is over, even at full health). Alive again, then the stand-up animation. True
		// when they were down and are up now
		bool StandUp(RE::StaticFunctionTag*, RE::Actor* a_actor)
		{
			if (!a_actor || a_actor->IsDead() || !a_actor->IsBleedingOut() || a_actor->IsPlayerRef()) {
				return false;
			}
			a_actor->SetLifeState(RE::ACTOR_LIFE_STATE::kAlive);
			a_actor->NotifyAnimationGraph("BleedOutStop");
			spdlog::info("stand up: {:08X} bleeding out now {}", a_actor->GetFormID(), a_actor->IsBleedingOut());
			return !a_actor->IsBleedingOut();
		}

		// (2.16) FAE_Controller.ForgetSpell: the combat list was made at the fight's start, so the spell stays out of it
		// until the next load (the list made after it no longer has it)
		void ForgotSpell(RE::StaticFunctionTag*, RE::Actor* a_actor, RE::SpellItem* a_spell)
		{
			if (!a_actor || !a_spell) {
				return;
			}
			{
				std::scoped_lock l{ g_lock };
				g_forgotten[a_actor->GetFormID()].insert(a_spell->GetFormID());
			}
			spdlog::info("forgotten: {:08X} won't cast {:08X} {} again in this session's fights", a_actor->GetFormID(), a_spell->GetFormID(), a_spell->GetName());
		}

		// (2.16) a forgotten spell taught again (a tome): the AI may cast it again
		void RememberSpell(RE::StaticFunctionTag*, RE::Actor* a_actor, RE::SpellItem* a_spell)
		{
			if (!a_actor || !a_spell) {
				return;
			}
			std::scoped_lock l{ g_lock };
			if (const auto it = g_forgotten.find(a_actor->GetFormID()); it != g_forgotten.end()) {
				it->second.erase(a_spell->GetFormID());
			}
		}

		// (2.16) after an equip in a fight: the combat AI makes its list again (the flag its own
		// update reads, inventory+0x1C4). True when a fight's list was there to flag
		bool RefreshCombatList(RE::StaticFunctionTag*, RE::Actor* a_actor)
		{
			if (!a_actor || a_actor->IsPlayerRef()) {
				return false;
			}
			auto* controller = a_actor->GetActorRuntimeData().combatController;
			auto* inventory = controller ? controller->inventory : nullptr;
			if (!inventory || inventory->parentController != controller) {
				return false;
			}
			inventory->dirty = true;
			return true;
		}

		// (2.16) what the AI does with a spell: 1 it may cast it, 0 never (Soul Trap, Detect Life, Telekinesis, Calm, Fear and
		// the like: the game's combat AI has no use for them), 2 a hostile spell on the caster (Fire Storm and its kind: the
		// game never casts those), as the game's own table of combat spells has it. A heal on someone else counts as
		// cast: the AI doesn't, but FAE's own after-fight heal does
		std::int32_t SpellAiUse(RE::StaticFunctionTag*, RE::SpellItem* a_spell)
		{
			if (!a_spell) {
				return 0;
			}
			using A = RE::EffectArchetypes::ArchetypeID;
			const bool self = a_spell->GetDelivery() == RE::MagicSystem::Delivery::kSelf;
			bool       any = false;
			bool       hostileSelf = false;
			for (const auto* eff : a_spell->effects) {
				const auto* mgef = eff ? eff->baseEffect : nullptr;
				if (!mgef) {
					continue;
				}
				const auto arch = mgef->GetArchetype();
				switch (arch) {
				case A::kSoulTrap:
				case A::kDetectLife:
				case A::kTelekinesis:
				case A::kNightEye:
				case A::kCalm:
				case A::kDemoralize:
				case A::kFrenzy:
				case A::kRally:
				case A::kEtherealize:
				case A::kSlowTime:
					continue;
				default:
					break;
				}
				if (mgef->IsHostile() && self) {
					hostileSelf = true;
					continue;
				}
				if (!mgef->IsHostile() && self && (arch == A::kValueModifier || arch == A::kPeakValueModifier || arch == A::kDualValueModifier)) {
					const auto av = mgef->data.primaryAV;
					if (av != RE::ActorValue::kHealth && av != RE::ActorValue::kMagicka && av != RE::ActorValue::kStamina &&
						av != RE::ActorValue::kWardPower && av != RE::ActorValue::kDamageResist) {
						continue;  // Waterbreathing, Fortify a skill on oneself and the like
					}
				}
				any = true;
			}
			if (any) {
				return 1;
			}
			return hostileSelf ? 2 : 0;
		}

		// (2.16) a boss by the game's records, at any level (FAE_Party.BossByRecord): a dungeon's Boss reference (location ref
		// type Skyrim.esm 000130F7, the one HasRefType reads), a dragon (ActorTypeDragon), a dragon priest, Dawnguard's boss
		// keyword, a named boss of the base game and its add-ons
		// (2.19, API 21) the spells akActor cast of one school (0 Destruction, 1 Restoration, 2 Conjuration, 3 Alteration,
		// 4 Illusion) since the last call; the count goes back to 0
		std::int32_t TakeCasts(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_school)
		{
			if (!a_actor || a_school < 0 || a_school > 4) {
				return 0;
			}
			std::scoped_lock l{ g_lock };
			const auto it = g_casts.find((static_cast<std::uint64_t>(a_actor->GetFormID()) << 3) | static_cast<std::uint64_t>(a_school));
			if (it == g_casts.end()) {
				return 0;
			}
			const auto n = it->second;
			g_casts.erase(it);
			return n;
		}

		// (2.19, API 21, idea 40) a sound of the game's interface by its descriptor's editor ID (UISpellLearned,
		// UIActivateFail): the tome handed to a follower learned or refused, as the player hears for their own
		void UiSound(RE::StaticFunctionTag*, RE::BSFixedString a_editorID)
		{
			if (!a_editorID.empty()) {
				RE::PlaySound(a_editorID.c_str());
			}
		}

		// (2.19, API 22, the author 17/12: "as magias e ações devem ter animações sempre") a scripted heal shown as a real cast
		// of FAE's show spell from akHealer's hand at akPatient (RealCast.cpp); false: not this time (hand busy, not loaded)
		bool CastShow(RE::StaticFunctionTag*, RE::Actor* a_healer, RE::Actor* a_patient, RE::SpellItem* a_spell)
		{
			return fae::realcast::Start(a_healer, a_spell, a_patient);
		}

		// (2.19, API 22) a shown cast of akActor still in flight
		bool CastShowBusy(RE::StaticFunctionTag*, RE::Actor* a_actor)
		{
			return fae::realcast::Busy(a_actor);
		}

		// (2.19, API 21) akActor's real hits of one kind since the last call (0 one-handed, 1 two-handed, 2 bow or crossbow
		// dealt; 3 blocked, 4 taken; 5 sneak attacks); the count goes back to 0
		std::int32_t TakeHits(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_kind)
		{
			if (!a_actor || a_kind < 0 || a_kind > 5) {
				return 0;
			}
			std::scoped_lock l{ g_lock };
			const auto it = g_hits.find((static_cast<std::uint64_t>(a_actor->GetFormID()) << 3) | static_cast<std::uint64_t>(a_kind));
			if (it == g_hits.end()) {
				return 0;
			}
			const auto n = it->second;
			g_hits.erase(it);
			return n;
		}

		bool IsBoss(RE::StaticFunctionTag*, RE::Actor* a_actor)
		{
			if (!a_actor || a_actor->IsPlayerRef()) {
				return false;
			}
			struct Forms
			{
				std::vector<RE::TESRace*> priests;
				std::vector<const RE::TESActorBase*> named;
				RE::BGSKeyword*           dragon{ nullptr };
				RE::BGSKeyword*           dawnguardBoss{ nullptr };
				RE::BGSLocationRefType*   boss{ nullptr };
			};
			static const Forms forms = [] {
				Forms f;
				auto* data = RE::TESDataHandler::GetSingleton();
				if (!data) {
					return f;
				}
				for (const auto& [id, file] : std::initializer_list<std::pair<RE::FormID, std::string_view>>{ { 0x131EF, "Skyrim.esm"sv }, { 0x3911A, "Dragonborn.esm"sv } }) {
					if (auto* race = data->LookupForm<RE::TESRace>(id, file)) {
						f.priests.push_back(race);
					}
				}
				constexpr std::pair<RE::FormID, std::string_view> kNamed[] = {
					{ 0x1E7D7, "Skyrim.esm"sv },      // Ancano
					{ 0x1B07C, "Skyrim.esm"sv },      // Mercer Frey
					{ 0x1BB28, "Skyrim.esm"sv },      // Jyrik Gauldurson
					{ 0xAB6FF, "Skyrim.esm"sv },      // Mikrul Gauldurson
					{ 0xA6842, "Skyrim.esm"sv },      // Sigdis Gauldurson
					{ 0xC1908, "Skyrim.esm"sv },      // Red Eagle
					{ 0x9CB66, "Skyrim.esm"sv },      // Malkoran
					{ 0xEBE2E, "Skyrim.esm"sv },      // Malkoran's shade
					{ 0x45F78, "Skyrim.esm"sv },      // Orchendor
					{ 0x28AD3, "Skyrim.esm"sv },      // Malyn Varen
					{ 0x4D246, "Skyrim.esm"sv },      // the Caller
					{ 0x3788, "Dawnguard.esm"sv },    // Vyrthur
					{ 0x1A73E, "Dawnguard.esm"sv },   // the Soul Cairn Reaper
					{ 0x15401, "Dawnguard.esm"sv },   // the Forgemaster and its tiers
					{ 0x15C45, "Dawnguard.esm"sv },
					{ 0x15C47, "Dawnguard.esm"sv },
					{ 0x15C48, "Dawnguard.esm"sv },
					{ 0x3BA7, "Dawnguard.esm"sv },    // Harkon and his combat forms
					{ 0xEC1C, "Dawnguard.esm"sv },
					{ 0xEC8A, "Dawnguard.esm"sv },
					{ 0x1A93D, "Dawnguard.esm"sv },
					{ 0x1FB98, "Dragonborn.esm"sv },  // Miraak's final fight
					{ 0x1A373, "Dragonborn.esm"sv },  // Haknir
					{ 0x285C3, "Dragonborn.esm"sv },  // the Ebony Warrior
					{ 0x19665, "Dragonborn.esm"sv },  // Karstaag
				};
				for (const auto& [id, file] : kNamed) {
					if (auto* npc = data->LookupForm<RE::TESNPC>(id, file)) {
						f.named.push_back(npc);
					}
				}
				f.dragon = data->LookupForm<RE::BGSKeyword>(0x35D59, "Skyrim.esm"sv);
				f.dawnguardBoss = data->LookupForm<RE::BGSKeyword>(0x1269F, "Dawnguard.esm"sv);
				f.boss = data->LookupForm<RE::BGSLocationRefType>(0x130F7, "Skyrim.esm"sv);
				return f;
			}();
			if (const auto* race = a_actor->GetRace(); race && std::ranges::find(forms.priests, race) != forms.priests.end()) {
				return true;
			}
			if ((forms.dragon && a_actor->HasKeyword(forms.dragon)) || (forms.dawnguardBoss && a_actor->HasKeyword(forms.dawnguardBoss))) {
				return true;
			}
			const auto named = [](const RE::TESActorBase* a_base) {
				return a_base && std::ranges::find(forms.named, a_base) != forms.named.end();
			};
			if (named(a_actor->GetActorBase())) {
				return true;
			}
			if (const auto* leveled = a_actor->extraList.GetByType<RE::ExtraLeveledCreature>(); leveled && named(leveled->originalBase)) {
				return true;
			}
			const auto* type = a_actor->extraList.GetByType<RE::ExtraLocationRefType>();
			return forms.boss && type && type->locRefType == forms.boss;
		}

		// (2.16) the game's EquipItem with no copy named puts on the plain copy first: a follower with a plain copy and a
		// tempered or enchanted one of the same item (a gift) wore the plain one. This puts on the best copy instead (an
		// enchantment first, then the most tempered). False: nothing to choose (one copy, no copy better than plain): the
		// caller uses EquipItem as before. The removal lock is never set (it would stay in the save)
		bool EquipBestCopy(RE::StaticFunctionTag*, RE::Actor* a_actor, RE::TESForm* a_item)
		{
			auto* bound = a_item ? a_item->As<RE::TESBoundObject>() : nullptr;
			if (!a_actor || !bound || a_actor->IsPlayerRef()) {
				return false;
			}
			auto inv = a_actor->GetInventory([bound](RE::TESBoundObject& a_obj) { return &a_obj == bound; });
			const auto it = inv.find(bound);
			if (it == inv.end() || it->second.first < 2 || !it->second.second || !it->second.second->extraLists) {
				return false;
			}
			RE::ExtraDataList* best = nullptr;
			float              bestHealth = 1.0f;
			bool               bestEnch = false;
			for (auto* xl : *it->second.second->extraLists) {
				if (!xl) {
					continue;
				}
				const bool ench = xl->HasType(RE::ExtraDataType::kEnchantment);
				float      health = 1.0f;
				if (const auto* xh = xl->GetByType<RE::ExtraHealth>()) {
					health = xh->health;
				}
				if ((ench && !bestEnch) || (ench == bestEnch && health > bestHealth)) {
					best = xl;
					bestHealth = health;
					bestEnch = ench;
				}
			}
			if (!best) {
				return false;  // only plain copies: EquipItem picks one of them anyway
			}
			if (best->HasType(RE::ExtraDataType::kWorn)) {
				return true;  // already on (a weapon: in the right hand)
			}
			if (best->HasType(RE::ExtraDataType::kWornLeft)) {
				// the best copy is in the left hand: a weapon asked for the right gets EquipItem as before (moving it
				// would empty the left hand); a piece of armor is on already
				return !bound->IsWeapon();
			}

			RE::ActorEquipManager::GetSingleton()->EquipObject(a_actor, bound, best, 1, nullptr, true, false, false, false);
			spdlog::info("best copy: {:08X} puts on the {} copy of {}", a_actor->GetFormID(), bestEnch ? "enchanted" : "tempered", bound->GetName());
			return true;
		}

		// (2.16) the carry limit the game applies: its "Get Max Carry Weight" perk entry included (CarryWeight alone misses it)
		float CarryLimit(RE::StaticFunctionTag*, RE::Actor* a_actor)
		{
			return a_actor ? a_actor->GetTotalCarryWeight() : 0.0f;
		}
	}

	// ---------------------------------------------------------------- (2.16) a staff's charge, counted with its user's perks
	//
	// When the game counts
	// an actor's items for the combat list (SetItemCount 44884; its copy inlined in the rebuild, 44879), a staff whose charge
	// is below its enchantment's cost WITHOUT perks is left out, though a use costs less with them (Serana's Rahgot's Staff:
	// ignored at 238 charge, a use 125). Both calls are rewritten to pass the actor whose list it is. Only a call
	// instruction (E8) is taken: anything else at the site is another mod's patch, left alone.
	namespace staff
	{
		using CostFn = float (*)(RE::MagicItem*, RE::Actor*);
		std::array<CostFn, 2> g_before{};

		template <std::size_t Site>
		float UseCost(RE::MagicItem* a_ench, RE::Actor* a_caster, RE::CombatInventory* a_inventory)
		{
			RE::NiPointer<RE::Actor> actor;
			if (auto* controller = a_inventory ? a_inventory->parentController : nullptr; controller && controller->inventory == a_inventory) {
				actor = controller->attackerHandle.get();
			}
			return g_before[Site](a_ench, actor ? actor.get() : a_caster);
		}

		// a stub between the site's call and UseCost: the inventory into r8 (as the site keeps it), then a jump
		void* MakeStub(std::span<const std::uint8_t> a_load, std::uintptr_t a_target)
		{
			constexpr std::array<std::uint8_t, 2> kMovRax{ 0x48, 0xB8 };  // mov rax, imm64
			constexpr std::array<std::uint8_t, 2> kJmpRax{ 0xFF, 0xE0 };  // jmp rax
			const std::size_t size = a_load.size() + kMovRax.size() + sizeof(a_target) + kJmpRax.size();
			auto*             code = static_cast<std::uint8_t*>(SKSE::GetTrampoline().allocate(size));
			auto*             at = code;
			std::memcpy(at, a_load.data(), a_load.size());
			at += a_load.size();
			std::memcpy(at, kMovRax.data(), kMovRax.size());
			at += kMovRax.size();
			std::memcpy(at, &a_target, sizeof(a_target));
			at += sizeof(a_target);
			std::memcpy(at, kJmpRax.data(), kJmpRax.size());
			return code;
		}

		template <std::size_t Site>
		bool Rewrite(const char* a_what, REL::RelocationID a_function, REL::VariantOffset a_offset, std::span<const std::uint8_t> a_load)
		{
			const REL::Relocation<std::uintptr_t> site{ a_function, a_offset };
			const auto*                           bytes = reinterpret_cast<const std::uint8_t*>(site.address());
			if (bytes[0] != 0xE8) {
				spdlog::warn("staff charge: the {} site is not a call (another mod's patch?): left alone", a_what);
				return false;
			}
			std::int32_t rel = 0;
			std::memcpy(&rel, bytes + 1, sizeof(rel));
			const auto target = site.address() + 5 + static_cast<std::intptr_t>(rel);
			// a call already sent outside the game's code: another plugin's patch (one with the same fix).
			// Chained, its thunk would run inside UseCost with another frame: left to it
			const auto& text = REL::Module::get().segment(REL::Segment::textx);
			if (target < text.address() || target >= text.address() + text.size()) {
				spdlog::warn("staff charge: the {} site is already patched by another plugin: left to it", a_what);
				return false;
			}
			g_before[Site] = reinterpret_cast<CostFn>(target);

			SKSE::GetTrampoline().write_call<5>(site.address(), reinterpret_cast<std::uintptr_t>(MakeStub(a_load, reinterpret_cast<std::uintptr_t>(&UseCost<Site>))));
			return true;
		}

		void Install()
		{
			// SetItemCount keeps the inventory in rbp at its call; the rebuild keeps it on its frame, at [rbp + disp32]
			constexpr std::array<std::uint8_t, 3> kFromRbp{ 0x49, 0x89, 0xE8 };  // mov r8, rbp
			std::array<std::uint8_t, 7>           fromFrame{ 0x4C, 0x8B, 0x85, 0, 0, 0, 0 };  // mov r8, [rbp + disp32]
			const auto                            disp = static_cast<std::int32_t>(REL::VariantOffset(0x140, 0xD0, 0).offset());
			std::memcpy(fromFrame.data() + 3, &disp, sizeof(disp));
			const bool count = Rewrite<0>("item count", REL::RelocationID(43653, 44884), REL::VariantOffset(0x4B, 0x43, 0), kFromRbp);
			const bool rebuild = Rewrite<1>("rebuild", REL::RelocationID(43648, 44879), REL::VariantOffset(0x56F, 0x2CA, 0), fromFrame);
			spdlog::info("staff charge: the combat list counts a staff's charge with its user's perks ({} of 2 sites)", static_cast<int>(count) + static_cast<int>(rebuild));
		}
	}

	void Install()
	{
		using namespace RE;
		HookOne<0>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterArmor_);
		HookOne<1>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterBoundItem_);
		HookOne<2>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterCloak_);
		HookOne<3>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterDisarm_);
		HookOne<4>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterInvisibility_);
		HookOne<5>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterLight_);
		HookOne<6>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterOffensive_);
		HookOne<7>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterParalyze_);
		HookOne<8>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterReanimate_);
		HookOne<9>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterRestore_);
		HookOne<10>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterScript_);
		HookOne<11>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterStagger_);
		HookOne<12>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterSummon_);
		HookOne<13>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterTargetEffect_);
		HookOne<14>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterWard_);
		spdlog::info("spells by role: the combat AI's spell check hooked (15 kinds)");
		HookMelee<0>(VTABLE_CombatInventoryItemMelee);
		HookMelee<1>(VTABLE_CombatInventoryItemOneHandedBlock);
		spdlog::info("Archer: the combat AI's melee check hooked (2 kinds)");
		{
			REL::Relocation<std::uintptr_t> vtbl{ VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterRestore_[0] };
			RestoreScore::func = vtbl.write_vfunc(0x0C, RestoreScore::thunk);
			spdlog::info("Healer: the combat AI's heal score hooked");
		}
		HookScore<0, Boost::kDamage>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterOffensive_);
		HookScore<1, Boost::kSummon>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterSummon_);
		HookScore<2, Boost::kSummon>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterReanimate_);
		HookScore<3, Boost::kArmor>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterArmor_);
		HookScore<4, Boost::kWard>(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterWard_);
		spdlog::info("best spell: damage, summon, armor and ward scores hooked; summons capped at the game's limit");
		staff::Install();
	}

	void RegisterSinks()
	{
		if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
			events->AddEventSink<RE::TESCombatEvent>(Sinks::Get());
			events->AddEventSink<RE::TESEquipEvent>(Sinks::Get());
			events->AddEventSink<RE::TESSpellCastEvent>(Sinks::Get());
			events->AddEventSink<RE::TESHitEvent>(Sinks::Get());
			spdlog::info("helmet only in combat: combat and equip events watched");
		}
	}

	void ForgetStowed(RE::FormID a_actorID, RE::FormID a_pieceID)
	{
		std::scoped_lock l{ g_lock };
		if (const auto it = g_watch.find(a_actorID); it != g_watch.end() && it->second == a_pieceID) {
			it->second = 0;  // (item 11) the helmet the player took off in the trade window is no longer put back on
		}
	}

	bool IsMember(RE::FormID a_id)
	{
		std::scoped_lock l{ g_lock };
		return g_members.contains(a_id) || g_track.contains(a_id);
	}

	void Reset()
	{
		// (review 2.14) another save or a new game: nothing kept from the last one (Papyrus tells the DLL again)
		std::scoped_lock l{ g_lock };
		g_masks.clear();
		g_watch.clear();
		g_logged.clear();
		g_healLogged.clear();
		g_archers.clear();
		g_anyArcher = false;
		g_helmets = false;
		g_track.clear();
		g_members.clear();
		g_swapped.clear();
		g_told.clear();
		g_forgotten.clear();
		g_heldLogged.clear();
		g_casts.clear();
		g_hits.clear();
		g_handLogged.clear();
		++g_gen;
	}

	bool Register(RE::BSScript::IVirtualMachine* a_vm)
	{
		a_vm->RegisterFunction("SetRoleSpells", kScript, SetRoleSpells, true);  // a map under its lock: any thread
		a_vm->RegisterFunction("ClearRoleSpells", kScript, ClearRoleSpells, true);
		a_vm->RegisterFunction("SetArcherAmmo", kScript, SetArcherAmmo, true);
		a_vm->RegisterFunction("HelmetMode", kScript, HelmetMode);
		a_vm->RegisterFunction("HelmetWatch", kScript, HelmetWatch);
		a_vm->RegisterFunction("HelmetOf", kScript, HelmetOf, true);
		a_vm->RegisterFunction("HelmetClear", kScript, HelmetClear, true);
		a_vm->RegisterFunction("ResetCount", kScript, ResetCount, true);
		a_vm->RegisterFunction("TakeEquipChanged", kScript, TakeEquipChanged, true);
		a_vm->RegisterFunction("FoesKnown", kScript, FoesKnown);  // reads the combat groups: on the main thread
		a_vm->RegisterFunction("HasEquipRestriction", kScript, HasEquipRestriction, true);  // static data: any thread
		a_vm->RegisterFunction("EquipRestricted", kScript, EquipRestricted);  // reads the inventory and effects: on the main thread
		a_vm->RegisterFunction("StandUp", kScript, StandUp);  // the actor's life state: on the main thread
		a_vm->RegisterFunction("ForgotSpell", kScript, ForgotSpell, true);              // a set under its lock: any thread
		a_vm->RegisterFunction("RememberSpell", kScript, RememberSpell, true);          // a set under its lock: any thread
		a_vm->RegisterFunction("RefreshCombatList", kScript, RefreshCombatList);        // the combat controller: on the main thread
		a_vm->RegisterFunction("SpellAiUse", kScript, SpellAiUse, true);                // static data: any thread
		a_vm->RegisterFunction("CarryLimit", kScript, CarryLimit);                      // perk entries: on the main thread
		a_vm->RegisterFunction("TakeCasts", kScript, TakeCasts, true);                  // a map under its lock: any thread
		a_vm->RegisterFunction("TakeHits", kScript, TakeHits, true);                    // a map under its lock: any thread
		a_vm->RegisterFunction("UiSound", kScript, UiSound);                            // the audio manager: on the main thread
		a_vm->RegisterFunction("CastShow", kScript, CastShow);                          // the hands and the caster: on the main thread
		a_vm->RegisterFunction("CastShowBusy", kScript, CastShowBusy, true);            // a list under its lock: any thread
		a_vm->RegisterFunction("IsBoss", kScript, IsBoss);                              // the actor's extra data: on the main thread
		a_vm->RegisterFunction("EquipBestCopy", kScript, EquipBestCopy);                // the inventory and the equip: on the main thread


		return true;
	}
}
