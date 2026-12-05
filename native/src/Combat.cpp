#include "PCH.h"

#include "Combat.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <optional>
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
				if (summon && !summon->IsDead()) {
					++alive;
				}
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
				const auto arch = mgef->GetArchetype();
				if (arch != RE::EffectArchetypes::ArchetypeID::kValueModifier && arch != RE::EffectArchetypes::ArchetypeID::kPeakValueModifier) {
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
				const float dur = eff->effectItem.duration > 0 ? static_cast<float>(eff->effectItem.duration) : 1.0f;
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
						weight += power / 30.0f;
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
			// (review 2.14) the hair slot alone counts only with armor on it: a mod's wig or hair piece stays
			return a_armor->HasPartOf(S::kHead) || (a_armor->HasPartOf(S::kHair) && a_armor->armorRating > 0);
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
			public RE::BSTEventSink<RE::TESEquipEvent>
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
	}

	void RegisterSinks()
	{
		if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
			events->AddEventSink<RE::TESCombatEvent>(Sinks::Get());
			events->AddEventSink<RE::TESEquipEvent>(Sinks::Get());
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
		return true;
	}
}
