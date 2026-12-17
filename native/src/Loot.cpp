#include "PCH.h"

#include "Loot.h"

#include <algorithm>
#include <cmath>
#include <vector>

#ifdef GetObject  // windows.h maps it to GetObjectA
#	undef GetObject
#endif

// Stage 2 of docs/ANALISE-DLL-HIBRIDO.md, the loot of the bodies:
//
// 3. A body turned to ash (a disintegration, a vampire's or a mod's ash pile): the body is hidden and an ash pile stands
//    in its place; the game links the two (ExtraAshPileRef), which Papyrus cannot read. FAE asks for the pile and loots
//    the body's inventory as it does a body lying there.
//
// 1 and 2. The armor a member weighs (from a body, a bag, another member, the forge's pile): FAE_Controller.TryEquipArmor
//    builds the score of the piece and of what it would replace in Papyrus, slot by slot, enchantment by enchantment,
//    for every piece and every member (a body's pieces took seconds each). The DLL first answers whether the piece is
//    surely not better: an upper bound of its score (armor rating + every effect at the role's highest weight, + 10% for
//    the uniform look) against a lower bound of what it would replace (their armor ratings, no enchantment). Only then
//    does Papyrus refuse it at once; any piece the bound can't settle goes through the full weighing as before, so the
//    choice of who takes what stays Papyrus's own.
//
// 4. A weapon on the ground next to a body (disarmed, knocked down, a death-drop mod): the references in range are read
//    here with FAE_Controller.DroppedToBody's rules, so Papyrus only goes through the few that can be the body's.

namespace fae::loot
{
	namespace
	{
		constexpr auto kScript = "FAE_Native"sv;

		// ---------------------------------------------------------------- (items 1 and 2) the armor bound

		bool HasKeywordID(RE::TESObjectARMO* a_armor, const char* a_edid)
		{
			auto* kw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>(a_edid);
			return kw && a_armor->HasKeyword(kw);
		}

		// FAE_Controller.IsJewelry / IsShield (ArmorBits): those always fit the role's armor classes
		bool JewelryOrShield(RE::TESObjectARMO* a_armor)
		{
			static constexpr const char* kinds[] = { "ArmorJewelry", "ClothingRing", "ClothingNecklace", "ClothingCirclet", "VendorItemJewelry", "ArmorShield" };
			for (const auto* k : kinds) {
				if (HasKeywordID(a_armor, k)) {
					return true;
				}
			}
			return (a_armor->GetSlotMask().underlying() & 0x200) != 0;
		}

		// FAE_Controller.ArmorClassBit: 1 light, 2 heavy, 4 clothing
		std::int32_t ClassBit(RE::TESObjectARMO* a_armor)
		{
			switch (a_armor->GetArmorType()) {
			case RE::BIPED_MODEL::ArmorType::kLightArmor:
				return 1;
			case RE::BIPED_MODEL::ArmorType::kHeavyArmor:
				return 2;
			default:
				return 4;
			}
		}

		// Papyrus Armor.GetArmorRating: the record's value (stored x100), whole points
		float RatingOf(RE::TESObjectARMO* a_armor)
		{
			return static_cast<float>(a_armor->armorRating / 100);
		}

		// FAE_Controller.EnchantScore at its highest: every effect (|magnitude|, 10 for none) at the role's highest weight
		float EnchantUpper(RE::TESObjectARMO* a_armor, float a_maxWeight)
		{
			auto* ench = a_armor->formEnchanting;
			if (!ench || a_maxWeight <= 0.0f) {
				return 0.0f;
			}
			float total = 0.0f;
			for (const auto* eff : ench->effects) {
				if (!eff) {
					continue;
				}
				float mag = std::fabs(eff->effectItem.magnitude);
				if (mag == 0.0f) {
					mag = 10.0f;
				}
				total += mag * a_maxWeight;
			}
			return total;
		}

		constexpr float kUnknown = 1.0e9f;

		// what an actor wears (armor only), read once per check
		std::vector<RE::TESObjectARMO*> Wearing(RE::Actor* a_actor)
		{
			std::vector<RE::TESObjectARMO*> wearing;
			for (auto& [item, data] : a_actor->GetInventory()) {
				auto* ar = item ? item->As<RE::TESObjectARMO>() : nullptr;
				if (ar && data.first > 0 && data.second && data.second->IsWorn()) {
					wearing.push_back(ar);
				}
			}
			return wearing;
		}

		// (items 1 and 2) how much better a_piece could at most be than what it would replace: <= 0 means
		// FAE_Controller.TryEquipArmor would surely say "not better". kUnknown when the bound can't tell (a bare body, a worn
		// piece the role doesn't wear, a hidden piece, nothing worn there, two worn pieces sharing a slot): Papyrus weighs
		// it in full. a_maxWeight: the role's highest enchantment weight; a_classMask: the armor classes the role wears
		// (1 light, 2 heavy, 4 clothing); a_uniform: the uniform look's 10% may apply; a_stowed: the helmet FAE keeps in the
		// bag out of a fight (FAE_Controller.StowedHelmet), counted as worn in an empty slot as Papyrus does
		float Margin(const std::vector<RE::TESObjectARMO*>& a_wearing, RE::TESObjectARMO* a_piece, float a_maxWeight, std::int32_t a_classMask, bool a_uniform, RE::TESObjectARMO* a_stowed)
		{
			const auto mask = a_piece->GetSlotMask().underlying();
			float      upper = RatingOf(a_piece) + EnchantUpper(a_piece, a_maxWeight);
			if (a_uniform) {
				upper *= 1.1f;
			}
			bool       ambiguous = false;
			const auto wornIn = [&](std::uint32_t a_bit) -> RE::TESObjectARMO* {
				RE::TESObjectARMO* found = nullptr;
				for (auto* ar : a_wearing) {
					if ((ar->GetSlotMask().underlying() & a_bit) != 0) {
						if (found && found != ar) {
							ambiguous = true;  // (review 2.14) two worn pieces in one slot: which one the game reports is unsure
						}
						found = found ? found : ar;
					}
				}
				return found;
			};
			if ((mask & 0x4) != 0 && !wornIn(0x4)) {
				return kUnknown;  // a bare body is never "not better"
			}
			std::vector<RE::TESObjectARMO*> worn;
			// the same walk as Papyrus: slots 30-60 in order, at most 8 pieces, the stowed helmet in an empty slot
			for (std::uint32_t bit = 1, n = 0; n < 31 && worn.size() < 8; ++n, bit <<= 1) {
				if ((mask & bit) == 0) {
					continue;
				}
				auto* w = wornIn(bit);
				if (!w && a_stowed && (a_stowed->GetSlotMask().underlying() & bit) != 0) {
					w = a_stowed;
				}
				if (!w || std::ranges::find(worn, w) != worn.end()) {
					continue;
				}
				const char* name = w->GetName();
				if (!name || !*name) {
					return kUnknown;  // Papyrus refuses it for its own reason
				}
				if (!JewelryOrShield(w) && (ClassBit(w) & a_classMask) == 0) {
					return kUnknown;  // a worn piece the role doesn't wear: any fitting piece is a big gain
				}
				worn.push_back(w);
			}
			if (ambiguous || worn.empty()) {
				return kUnknown;
			}
			float lower = 0.0f;
			for (auto* w : worn) {
				lower += RatingOf(w);  // temper below 1 counts as 1, an enchantment and the 10% only add
			}
			return upper - lower;
		}

		float ArmorMargin(RE::StaticFunctionTag*, RE::Actor* a_actor, RE::TESObjectARMO* a_piece, float a_maxWeight, std::int32_t a_classMask, bool a_uniform, RE::TESObjectARMO* a_stowed)
		{
			if (!a_actor || !a_piece) {
				return kUnknown;
			}
			return Margin(Wearing(a_actor), a_piece, a_maxWeight, a_classMask, a_uniform, a_stowed);
		}

		// (item 2, a body's loot in one call) the armor pieces among a_items surely not better for any of a_takers (each
		// with their role's highest weight, armor classes and stowed helmet, as ArmorMargin): FAE_Controller.ScanOneCorpse
		// skips their weighing for every member at once
		std::vector<RE::TESForm*> SurelyWorseForAll(RE::StaticFunctionTag*, std::vector<RE::TESForm*> a_items, std::vector<RE::Actor*> a_takers,
			std::vector<float> a_maxWeights, std::vector<std::int32_t> a_classMasks, bool a_uniform, std::vector<RE::TESForm*> a_stowed)
		{
			std::vector<RE::TESForm*> worse;
			const auto                n = a_takers.size();
			if (n == 0 || a_maxWeights.size() != n || a_classMasks.size() != n || a_stowed.size() != n) {
				return worse;
			}
			std::vector<std::vector<RE::TESObjectARMO*>> wearing(n);
			for (std::size_t t = 0; t < n; ++t) {
				if (!a_takers[t]) {
					return worse;  // a hole in the list: nothing is settled
				}
				wearing[t] = Wearing(a_takers[t]);
			}
			for (auto* item : a_items) {
				auto* ar = item ? item->As<RE::TESObjectARMO>() : nullptr;
				if (!ar) {
					continue;
				}
				bool all = true;
				for (std::size_t t = 0; t < n && all; ++t) {
					all = Margin(wearing[t], ar, a_maxWeights[t], a_classMasks[t], a_uniform, a_stowed[t] ? a_stowed[t]->As<RE::TESObjectARMO>() : nullptr) <= 0.0f;
				}
				if (all) {
					worse.push_back(item);
				}
			}
			return worse;
		}

		// ---------------------------------------------------------------- (items 1 and 2) the weapon bound

		bool ShieldOnly(RE::TESObjectARMO* a_armor);  // below, with the body's codes

		// FAE_Controller.GetWeaponKind: 0 sword, 1 dagger, 2 war axe, 3 mace, 4 greatsword, 5 battleaxe, 6 warhammer, 7 bow,
		// 8 crossbow, 9 staff; -1 none
		std::int32_t KindOf(RE::TESObjectWEAP* a_w)
		{
			using T = RE::WEAPON_TYPE;
			switch (a_w->GetWeaponType()) {
			case T::kOneHandSword:
				return 0;
			case T::kOneHandDagger:
				return 1;
			case T::kOneHandAxe:
				return 2;
			case T::kOneHandMace:
				return 3;
			case T::kTwoHandSword:
				return 4;
			case T::kTwoHandAxe:
				{
					static auto* kw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("WeapTypeWarhammer");
					return kw && a_w->HasKeyword(kw) ? 6 : 5;
				}
			case T::kBow:
				return 7;
			case T::kStaff:
				return 9;
			case T::kCrossbow:
				return 8;
			default:
				return -1;
			}
		}

		// FAE_Controller.WeaponClass: 0 one-handed melee, 1 two-handed melee, 2 ranged, 3 staff
		std::int32_t ClassOfKind(std::int32_t a_kind)
		{
			if (a_kind >= 0 && a_kind <= 3) {
				return 0;
			}
			if (a_kind >= 4 && a_kind <= 6) {
				return 1;
			}
			if (a_kind == 7 || a_kind == 8) {
				return 2;
			}
			return a_kind == 9 ? 3 : -1;
		}

		// FAE_Controller.WeaponScore without its enchantment (damage x speed, a speed of 0 counting 1): the least it scores
		float WeaponBase(RE::TESObjectWEAP* a_w)
		{
			const float speed = a_w->weaponData.speed > 0.0f ? a_w->weaponData.speed : 1.0f;
			return static_cast<float>(a_w->attackDamage) * speed;
		}

		// FAE_Controller.WeaponScore at its highest: every effect at least 10 (a staff's and a weapon's rule) at the role's
		// highest weight, never under 0.5 (a weapon's floor)
		float WeaponUpper(RE::TESObjectWEAP* a_w, float a_maxWeight)
		{
			float total = WeaponBase(a_w);
			if (auto* ench = a_w->formEnchanting) {
				const float w = (std::max)(a_maxWeight, 0.5f);
				for (const auto* eff : ench->effects) {
					if (eff) {
						total += (std::max)(std::fabs(eff->effectItem.magnitude), 10.0f) * w;
					}
				}
			}
			return total;
		}

		// (items 1 and 2) FAE_Controller.TryEquipWeapon would surely refuse a_w: not enough better for the right hand (the
		// gain at most below the least 1 point / 5% asked) and the left hand surely refused too (no dual wield for the role,
		// not one-handed, a shield on, or no one-hander in the right hand). Anything else: Papyrus weighs it in full.
		// a_kindMask: bit k for each weapon kind the role uses; a_dual: the role dual wields
		bool WeaponWorse(const std::vector<RE::TESObjectARMO*>& a_wearing, RE::Actor* a_actor, RE::TESObjectWEAP* a_w, float a_maxWeight, std::int32_t a_kindMask, bool a_dual)
		{
			const auto kind = KindOf(a_w);
			if (kind < 0) {
				return false;
			}
			auto* curForm = a_actor->GetEquippedObject(false);
			auto* cur = curForm ? curForm->As<RE::TESObjectWEAP>() : nullptr;
			if (!cur) {
				return false;  // an empty hand: a big gain
			}
			const auto curKind = KindOf(cur);
			// (review 2.14) only a shield really in the left hand (a mod's shield worn on the back must not count: the DLL
			// would then refuse a second weapon Papyrus allows)
			auto* leftForm = a_actor->GetEquippedObject(true);
			auto* leftArmor = leftForm ? leftForm->As<RE::TESObjectARMO>() : nullptr;
			const bool shieldOn = leftArmor && (leftArmor->GetSlotMask().underlying() & 0x200) != 0;
			const bool leftRefused = !a_dual || ClassOfKind(kind) != 0 || shieldOn || ClassOfKind(curKind) != 0;
			if (!leftRefused) {
				return false;
			}
			if (curKind < 0 || (a_kindMask & (1 << curKind)) == 0) {
				return false;  // what they hold isn't the role's: any fitting weapon is a big gain
			}
			if (ClassOfKind(kind) == 0 && ClassOfKind(curKind) == 1) {
				return false;  // a one-hander may bring a spare shield back: weighed in full
			}
			const float curLow = WeaponBase(cur);  // temper below 1 counts as 1, an enchantment only adds
			const float gainUp = WeaponUpper(a_w, a_maxWeight) - curLow;
			const float minLow = (std::max)(1.0f, curLow * 0.05f);
			return gainUp < minLow;
		}

		bool WeaponSurelyWorse(RE::StaticFunctionTag*, RE::Actor* a_actor, RE::TESObjectWEAP* a_w, float a_maxWeight, std::int32_t a_kindMask, bool a_dual)
		{
			if (!a_actor || !a_w) {
				return false;
			}
			return WeaponWorse(Wearing(a_actor), a_actor, a_w, a_maxWeight, a_kindMask, a_dual);
		}

		// ---------------------------------------------------------------- (item 2) a body's items in one call

		bool JewelryOnly(RE::TESObjectARMO* a_armor)
		{
			static constexpr const char* kinds[] = { "ArmorJewelry", "ClothingRing", "ClothingNecklace", "ClothingCirclet", "VendorItemJewelry" };
			for (const auto* k : kinds) {
				if (HasKeywordID(a_armor, k)) {
					return true;
				}
			}
			return false;
		}

		bool ShieldOnly(RE::TESObjectARMO* a_armor)
		{
			return HasKeywordID(a_armor, "ArmorShield") || (a_armor->GetSlotMask().underlying() & 0x200) != 0;
		}

		// FAE_Controller.IsToken: no name, or nothing worth and weightless (a leveled list or form list never)
		bool Token(RE::TESForm* a_item)
		{
			if (!a_item) {
				return true;
			}
			if (a_item->Is(RE::FormType::LeveledItem) || a_item->Is(RE::FormType::FormList)) {
				return false;
			}
			const char* name = a_item->GetName();
			if (!name || !*name) {
				return true;
			}
			return a_item->GetGoldValue() <= 0 && a_item->GetWeight() <= 0.0f;
		}

		// FAE_Controller.EnchantMagnitude: every effect's |magnitude|, at most 100 each
		float EnchantMag(RE::EnchantmentItem* a_ench)
		{
			float total = 0.0f;
			if (a_ench) {
				for (const auto* eff : a_ench->effects) {
					if (eff) {
						total += (std::min)(std::fabs(eff->effectItem.magnitude), 100.0f);
					}
				}
			}
			return total;
		}

		// FAE_Controller.BetterForPlayer would surely answer False (its role checks only add more False; the player's temper
		// and enchantment only add to what they have): the piece is not offered to the player first
		bool SurelyNotForPlayer(RE::TESForm* a_item, const std::vector<RE::TESObjectARMO*>& a_playerWears, RE::PlayerCharacter* a_player)
		{
			if (auto* ar = a_item->As<RE::TESObjectARMO>()) {
				if (!ar->GetPlayable() || JewelryOnly(ar)) {
					return true;
				}
				const auto mask = ar->GetSlotMask().underlying();
				for (std::uint32_t bit = 1, n = 0; n < 32; ++n, bit <<= 1) {
					if ((mask & bit) == 0) {
						continue;
					}
					RE::TESObjectARMO* worn = nullptr;
					for (auto* w : a_playerWears) {
						if ((w->GetSlotMask().underlying() & bit) != 0) {
							if (worn && worn != w) {
								return false;  // two pieces in one slot: Papyrus asks
							}
							worn = worn ? worn : w;
						}
					}
					if (!worn || ShieldOnly(worn) != ShieldOnly(ar) || ClassBit(worn) != ClassBit(ar)) {
						return true;
					}
					return RatingOf(ar) + EnchantMag(ar->formEnchanting) * 0.5f <= RatingOf(worn);
				}
				return true;
			}
			if (auto* w = a_item->As<RE::TESObjectWEAP>()) {
				if (!w->GetPlayable()) {
					return true;
				}
				auto* curForm = a_player->GetEquippedObject(false);
				auto* cur = curForm ? curForm->As<RE::TESObjectWEAP>() : nullptr;
				if (!cur || cur->GetWeaponType() != w->GetWeaponType()) {
					return true;
				}
				const float theirs = static_cast<float>(w->attackDamage) * w->weaponData.speed + EnchantMag(w->formEnchanting) * 0.5f;
				return theirs <= static_cast<float>(cur->attackDamage) * cur->weaponData.speed;
			}
			return false;
		}

		// (item 2) one code per item of a body, for FAE_Controller.ScanOneCorpse: +1 skip (IsToken, or in a_listed: the
		// pieces the body's lists mark as from a bag, from the player or given), +2 surely not better for the player
		// (BetterForPlayer needn't be asked), +4 armor surely not better for any of a_takers (the SurelyWorseForAll bound;
		// never jewelry: an elemental ring may still go to the reserve kit)
		std::vector<std::int32_t> CorpseItemCodes(RE::StaticFunctionTag*, std::vector<RE::TESForm*> a_items, std::vector<RE::TESForm*> a_listed,
			std::vector<RE::Actor*> a_takers, std::vector<float> a_maxWeights, std::vector<std::int32_t> a_classMasks, bool a_uniform, std::vector<RE::TESForm*> a_stowed,
			std::vector<std::int32_t> a_kindMasks, std::vector<std::int32_t> a_duals)
		{
			std::vector<std::int32_t> codes(a_items.size(), 0);
			auto*                     player = RE::PlayerCharacter::GetSingleton();
			if (!player) {
				return codes;
			}
			const auto playerWears = Wearing(player);
			const auto n = a_takers.size();
			bool       takersOk = n > 0 && a_maxWeights.size() == n && a_classMasks.size() == n && a_stowed.size() == n && a_kindMasks.size() == n && a_duals.size() == n;
			std::vector<std::vector<RE::TESObjectARMO*>> wearing;
			if (takersOk) {
				wearing.resize(n);
				for (std::size_t t = 0; t < n && takersOk; ++t) {
					takersOk = a_takers[t] != nullptr;
					if (takersOk) {
						wearing[t] = Wearing(a_takers[t]);
					}
				}
			}
			for (std::size_t i = 0; i < a_items.size(); ++i) {
				auto* item = a_items[i];
				if (Token(item) || std::ranges::find(a_listed, item) != a_listed.end()) {
					codes[i] = 1;
					continue;
				}
				std::int32_t code = 0;
				if (item->Is(RE::FormType::Armor) || item->Is(RE::FormType::Weapon)) {
					if (SurelyNotForPlayer(item, playerWears, player)) {
						code += 2;
					}
				}
				auto* ar = item->As<RE::TESObjectARMO>();
				if (ar && takersOk && !JewelryOnly(ar)) {
					bool all = true;
					for (std::size_t t = 0; t < n && all; ++t) {
						auto* st = a_stowed[t] ? a_stowed[t]->As<RE::TESObjectARMO>() : nullptr;
						all = Margin(wearing[t], ar, a_maxWeights[t], a_classMasks[t], a_uniform, st) <= 0.0f;
					}
					if (all) {
						code += 4;
					}
				}
				auto* wp = item->As<RE::TESObjectWEAP>();
				if (wp && takersOk) {
					bool all = true;
					for (std::size_t t = 0; t < n && all; ++t) {
						all = WeaponWorse(wearing[t], a_takers[t], wp, a_maxWeights[t], a_kindMasks[t], a_duals[t] != 0);
					}
					if (all) {
						code += 4;
					}
				}
				codes[i] = code;
			}
			return codes;
		}

		// ---------------------------------------------------------------- (perf 2.14.7) the group sale's first sort

		bool KwStr(RE::TESForm* a_form, const char* a_edid)
		{
			auto* kf = a_form->As<RE::BGSKeywordForm>();
			return kf && kf->HasKeywordString(a_edid);
		}

		// FAE_Extra.Sellable's checks that depend on the piece alone, the same in every bag: worth something, playable, not
		// a token (IsToken); a weapon or armor not enchanted (its base form, as Papyrus's GetEnchantment) nor rare (IsRare:
		// DaedricArtifact, MagicDisallowEnchanting); a misc object a clutter piece (VendorItemClutter, none of ore, hide,
		// animal part, firewood, gem; never gold, a lockpick or firewood by ID). Anything else is never sold
		bool SaleStatic(RE::TESForm* a_item)
		{
			if (!a_item || a_item->GetGoldValue() <= 0 || !a_item->GetPlayable() || Token(a_item)) {
				return false;
			}
			if (auto* w = a_item->As<RE::TESObjectWEAP>()) {
				return !w->formEnchanting && !KwStr(w, "DaedricArtifact") && !KwStr(w, "MagicDisallowEnchanting");
			}
			if (auto* ar = a_item->As<RE::TESObjectARMO>()) {
				return !ar->formEnchanting && !KwStr(ar, "DaedricArtifact") && !KwStr(ar, "MagicDisallowEnchanting");
			}
			if (!a_item->Is(RE::FormType::Misc)) {
				return false;  // a soul gem or a key has its own form type; a book, a potion... never
			}
			const auto id = a_item->GetFormID();
			if (id == 0x0000000F || id == 0x0000000A || id == 0x0006F993) {
				return false;
			}
			static constexpr const char* notClutter[] = { "VendorItemOreIngot", "VendorItemAnimalHide", "VendorItemAnimalPart", "VendorItemFirewood", "VendorItemGem" };
			if (!KwStr(a_item, "VendorItemClutter")) {
				return false;
			}
			for (const auto* k : notClutter) {
				if (KwStr(a_item, k)) {
					return false;
				}
			}
			return true;
		}

		// (perf 2.14.7) the pieces among a_items that a_owner holds and that pass SaleStatic, in a_items' order: FAE_Extra
		// asks the per-bag checks (the owner's lists, who wants it) only for these. On the main thread (the inventory)
		std::vector<RE::TESForm*> SaleCandidates(RE::StaticFunctionTag*, RE::Actor* a_owner, std::vector<RE::TESForm*> a_items)
		{
			std::vector<RE::TESForm*> out;
			if (!a_owner || a_items.empty()) {
				return out;
			}
			const auto counts = a_owner->GetInventoryCounts();
			for (auto* item : a_items) {
				auto* bound = item ? item->As<RE::TESBoundObject>() : nullptr;
				if (!bound) {
					continue;
				}
				const auto it = counts.find(bound);
				if (it == counts.end() || it->second <= 0 || !SaleStatic(item)) {
					continue;
				}
				out.push_back(item);
			}
			return out;
		}

		// (item 3) the ash pile the body became, None when it didn't
		RE::TESObjectREFR* AshPileOf(RE::StaticFunctionTag*, RE::Actor* a_body)
		{
			if (!a_body) {
				return nullptr;
			}
			auto pile = a_body->extraList.GetAshPileRef().get();
			return pile ? pile.get() : nullptr;
		}

		// (2.18, FAI note 11/12) True when a healing circle stands within 300 units of a_actor: the FAI Healer's (Skyrim's
		// CircleVitalityHazard 0B62EA, placed by FollowerAutoInstinct.dll, deleted when it ends). FAE then leaves that one
		// to the circle instead of spending a heal or a potion on them too
		bool InHealCircle(RE::StaticFunctionTag*, RE::Actor* a_actor)
		{
			auto* tes = RE::TES::GetSingleton();
			if (!a_actor || !tes) {
				return false;
			}
			static auto* circle = RE::TESDataHandler::GetSingleton()->LookupForm(0x0B62EA, "Skyrim.esm"sv);
			if (!circle) {
				return false;
			}
			bool found = false;
			tes->ForEachReferenceInRange(a_actor, 300.0f, [&](RE::TESObjectREFR* a_ptr) {
				if (a_ptr && a_ptr->GetBaseObject() == circle && !a_ptr->IsDisabled() && !a_ptr->IsDeleted()) {
					found = true;
					return RE::BSContainer::ForEachResult::kStop;
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return found;
		}

		// (item 4) the weapons dropped in this game session (dynamic references) within a_radius of the body, enabled and
		// loaded, not a faction's, on the same floor (less than a_height apart): FAE_Controller.DroppedToBody
		// still checks each one
		std::vector<RE::TESObjectREFR*> DroppedWeaponsNear(RE::StaticFunctionTag*, RE::Actor* a_body, float a_radius, float a_height)
		{
			std::vector<RE::TESObjectREFR*> found;
			auto*                           tes = RE::TES::GetSingleton();
			if (!a_body || !tes || a_radius <= 0.0f) {
				return found;
			}
			const float z = a_body->GetPositionZ();
			tes->ForEachReferenceInRange(a_body, a_radius, [&](RE::TESObjectREFR* a_ptr) {
				if (!a_ptr) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				auto& a_ref = *a_ptr;
				auto* obj = a_ref.GetBaseObject();
				if (!obj || !obj->Is(RE::FormType::Weapon) || !a_ref.IsDynamicForm() || a_ref.IsDisabled() || a_ref.IsDeleted() || !a_ref.Is3DLoaded()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				if (std::fabs(a_ref.GetPositionZ() - z) >= a_height) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				// (review 2.14) the reference's own owner only (the engine's GetOwner falls back to the cell's: a weapon dropped
				// in an inn would read as the innkeeper's). A faction's is skipped; a person's is left to DroppedToBody, which
				// lets only the dead's own through
				if (auto* owner = a_ref.extraList.GetOwner(); owner && owner->Is(RE::FormType::Faction)) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				found.push_back(std::addressof(a_ref));
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return found;
		}
	}

	namespace
	{
		// ---------------------------------------------------------------- (after 2.14.5) soul gems, one by one

		// FAE_Controller.SoulEnergy: the charge a soul gives a weapon. (2.16) The game's own value first (iSoulLevelValue*:
		// a mod may change them), the base game's below
		float SoulCharge(RE::SOUL_LEVEL a_level)
		{
			const char* name = nullptr;
			switch (a_level) {
			case RE::SOUL_LEVEL::kPetty:
				name = "iSoulLevelValuePetty";
				break;
			case RE::SOUL_LEVEL::kLesser:
				name = "iSoulLevelValueLesser";
				break;
			case RE::SOUL_LEVEL::kCommon:
				name = "iSoulLevelValueCommon";
				break;
			case RE::SOUL_LEVEL::kGreater:
				name = "iSoulLevelValueGreater";
				break;
			case RE::SOUL_LEVEL::kGrand:
				name = "iSoulLevelValueGrand";
				break;
			default:
				break;
			}
			if (auto* settings = name ? RE::GameSettingCollection::GetSingleton() : nullptr) {
				if (auto* setting = settings->GetSetting(name); setting && setting->GetInteger() > 0) {
					return static_cast<float>(setting->GetInteger());
				}
			}
			switch (a_level) {

			case RE::SOUL_LEVEL::kPetty:
				return 250.0f;
			case RE::SOUL_LEVEL::kLesser:
				return 500.0f;
			case RE::SOUL_LEVEL::kCommon:
				return 1000.0f;
			case RE::SOUL_LEVEL::kGreater:
				return 2000.0f;
			case RE::SOUL_LEVEL::kGrand:
				return 3000.0f;
			default:
				return 0.0f;
			}
		}

		struct GemUnit
		{
			RE::TESSoulGem*    gem{ nullptr };
			RE::ExtraDataList* xList{ nullptr };  // none: the gems with no extra data of their own
			RE::SOUL_LEVEL     soul{ RE::SOUL_LEVEL::kNone };
			std::int32_t       count{ 0 };
		};

		// Every filled gem a_owner carries, each with its own soul. A gem the player filled (Soul Trap) is the empty gem's
		// form with the soul on that gem's extra data, which SoulGem.GetSoulSize can't see (it reads the form); a gem found
		// already filled is a form of its own with the soul in it. Never a reusable gem (Azura's Star, the Black Star: the
		// game's ReusableSoulGem keyword), a quest's gem, nor (a_noFavorites) one the player favorited
		std::vector<GemUnit> FilledGems(RE::TESObjectREFR* a_owner, bool a_noFavorites)
		{
			std::vector<GemUnit> found;
			if (!a_owner) {
				return found;
			}
			auto inv = a_owner->GetInventory([](RE::TESBoundObject& a_obj) { return a_obj.Is(RE::FormType::SoulGem); });
			for (auto& [obj, data] : inv) {
				auto* gem = obj ? obj->As<RE::TESSoulGem>() : nullptr;
				auto& entry = data.second;
				if (!gem || data.first <= 0 || gem->HasKeywordString("ReusableSoulGem") || (entry && entry->IsQuestObject())) {
					continue;
				}
				std::int32_t listed = 0;
				bool         favorite = false;  // a favorite of this form: the units with no list of their own are left too
				if (entry && entry->extraLists) {
					for (auto* xl : *entry->extraLists) {
						if (!xl) {
							continue;
						}
						const auto n = xl->GetCount();
						listed += n;
						if (a_noFavorites && xl->HasType(RE::ExtraDataType::kHotkey)) {
							favorite = true;
						}
						auto soul = xl->GetSoulLevel();
						if (soul == RE::SOUL_LEVEL::kNone) {
							soul = gem->GetContainedSoul();
						}
						if (soul == RE::SOUL_LEVEL::kNone || n <= 0 || (a_noFavorites && xl->HasType(RE::ExtraDataType::kHotkey)) || xl->HasQuestObjectAlias()) {
							continue;
						}
						found.push_back({ gem, xl, soul, n });
					}
				}
				// (review) RemoveItem with no list lets the game pick the unit, which could be the favorite
				if (data.first > listed && !favorite && gem->GetContainedSoul() != RE::SOUL_LEVEL::kNone) {
					found.push_back({ gem, nullptr, gem->GetContainedSoul(), data.first - listed });
				}
			}
			return found;
		}

		// The soul (1 petty ... 5 grand; 0: no filled gem) of the gem picked from a_owner's bag: the smallest that gives
		// a_need of charge, else the biggest there is (a_need 0: the smallest of all, the big souls kept). a_take: that
		// very gem is removed (Papyrus's RemoveItem of the form could take another of the same form, an empty one)
		std::int32_t TakeSoul(RE::StaticFunctionTag*, RE::TESObjectREFR* a_owner, float a_need, bool a_take, bool a_noFavorites)
		{
			auto gems = FilledGems(a_owner, a_noFavorites);
			if (gems.empty()) {
				return 0;
			}
			std::ranges::stable_sort(gems, {}, [](const GemUnit& a_unit) { return SoulCharge(a_unit.soul); });
			auto pick = std::ranges::find_if(gems, [a_need](const GemUnit& a_unit) { return SoulCharge(a_unit.soul) >= a_need; });
			if (pick == gems.end()) {
				pick = std::prev(gems.end());
			}
			const auto soul = pick->soul;
			if (a_take) {
				a_owner->RemoveItem(pick->gem, 1, RE::ITEM_REMOVE_REASON::kRemove, pick->xList, nullptr);
			}
			return static_cast<std::int32_t>(soul);
		}

		// how many filled gems a_owner carries (as TakeSoul sees them, favorites counted)
		std::int32_t FilledGemCount(RE::StaticFunctionTag*, RE::TESObjectREFR* a_owner)
		{
			std::int32_t total = 0;
			for (const auto& unit : FilledGems(a_owner, false)) {
				total += unit.count;
			}
			return total;
		}

		// (after 2.14.5, API 14) The charge of the weapon a_actor wears in a_hand (1 right, 0 left) set to a_charge. While a
		// weapon is worn, casts and hits spend the actor value (Right/LeftItemCharge); the item (ExtraCharge on the worn
		// unit, what WornObject.GetItemCharge reads) keeps the charge it had when put on until it is taken off (test 09/12).
		// Both are set, so FAE's reads and the weapon once taken off agree. False: no worn weapon in that hand
		bool SetWornCharge(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_hand, float a_charge)
		{
			if (!a_actor || a_charge < 0.0f) {
				return false;
			}
			const bool left = a_hand == 0;
			auto*      worn = a_actor->GetEquippedObject(left);
			if (!worn || !worn->Is(RE::FormType::Weapon)) {
				return false;
			}
			const auto wornType = left ? RE::ExtraDataType::kWornLeft : RE::ExtraDataType::kWorn;
			auto       inv = a_actor->GetInventory([worn](RE::TESBoundObject& a_obj) { return &a_obj == worn; });
			for (auto& [obj, data] : inv) {
				auto& entry = data.second;
				if (!entry || !entry->extraLists) {
					continue;
				}
				for (auto* xl : *entry->extraLists) {
					if (!xl || !xl->HasType(wornType)) {
						continue;
					}
					if (auto* xCharge = xl->GetByType<RE::ExtraCharge>()) {
						xCharge->charge = a_charge;
					} else {
						auto* added = RE::BSExtraData::Create<RE::ExtraCharge>();
						if (!added) {
							return false;
						}
						added->charge = a_charge;
						xl->Add(added);
					}
					const auto av = left ? RE::ActorValue::kLeftItemCharge : RE::ActorValue::kRightItemCharge;
					auto*      owner = a_actor->AsActorValueOwner();
					const auto now = owner->GetActorValue(av);
					if (a_charge > now) {
						owner->RestoreActorValue(av, a_charge - now);
						// (2.16, test 12/12) the actor value's base is the charge the weapon had when put on, and a restore
						// only takes back what was spent: a staff put on nearly empty stayed nearly empty. The base is
						// raised by what is still missing (setav does the same)
						if (const auto after = owner->GetActorValue(av); after < a_charge) {
							owner->SetBaseActorValue(av, owner->GetBaseActorValue(av) + (a_charge - after));
						}
					}
					return true;
				}
			}
			return false;
		}

		// (2.16) the copy of a_item a_actor carries but does not wear with the least charge (an enchanted weapon taken off:
		// the game puts a staff away once it is empty). Its most is the weapon's enchantment amount; a copy with no
		// ExtraCharge is full. a_charge: its charge now. Nullptr: no such copy, or every copy carried is full
		RE::ExtraDataList* EmptiestCarried(RE::Actor* a_actor, RE::TESForm* a_item, float& a_charge, float& a_max)
		{
			auto* weap = a_item ? a_item->As<RE::TESObjectWEAP>() : nullptr;
			if (!a_actor || !weap || !weap->formEnchanting) {
				return nullptr;
			}
			a_max = static_cast<float>(weap->amountofEnchantment);
			if (a_max <= 0.0f) {
				return nullptr;
			}
			auto               inv = a_actor->GetInventory([weap](RE::TESBoundObject& a_obj) { return &a_obj == weap; });
			RE::ExtraDataList* best = nullptr;
			float              bestCharge = a_max;
			for (auto& [obj, data] : inv) {
				auto& entry = data.second;
				if (!entry || !entry->extraLists) {
					continue;
				}
				for (auto* xl : *entry->extraLists) {
					if (!xl || xl->HasType(RE::ExtraDataType::kWorn) || xl->HasType(RE::ExtraDataType::kWornLeft)) {
						continue;
					}
					const auto* xCharge = xl->GetByType<RE::ExtraCharge>();
					if (xCharge && xCharge->charge < bestCharge) {
						best = xl;
						bestCharge = xCharge->charge;
					}
				}
			}
			a_charge = bestCharge;
			return best;
		}

		// (2.16) how much charge the emptiest carried copy of a_item lacks (0: none carried, or all full)
		float CarriedChargeRoom(RE::StaticFunctionTag*, RE::Actor* a_actor, RE::TESForm* a_item)
		{
			float charge = 0.0f;
			float max = 0.0f;
			// (review 12/12) a spend kept across equips can leave a negative charge: counted from 0, as AddCarriedCharge
			return EmptiestCarried(a_actor, a_item, charge, max) ? max - (std::max)(0.0f, charge) : 0.0f;
		}

		// (2.16) a_energy added to the emptiest carried copy of a_item, up to its most (from 0 when the kept spend left it
		// negative). a_hand 0 left / 1 right: that same copy put in that hand (EquipObject with no slot always takes the
		// right; EquipItem could take another copy), with the hand's kept spend cleared first: the staff was put away, and a
		// spend left there would put the staff back on empty (review 12/12). Below 0: not put on. False: no copy to fill
		bool AddCarriedCharge(RE::StaticFunctionTag*, RE::Actor* a_actor, RE::TESForm* a_item, float a_energy, std::int32_t a_hand)
		{
			float charge = 0.0f;
			float max = 0.0f;
			auto* xl = a_energy > 0.0f ? EmptiestCarried(a_actor, a_item, charge, max) : nullptr;
			auto* xCharge = xl ? xl->GetByType<RE::ExtraCharge>() : nullptr;
			if (!xCharge) {
				return false;
			}
			xCharge->charge = (std::min)(max, (std::max)(0.0f, charge) + a_energy);
			auto* weap = a_item->As<RE::TESObjectWEAP>();
			if (a_hand >= 0 && weap) {
				const bool left = a_hand == 0;
				// cleared unless that hand holds an enchanted weapon (whose charge it is); a spell the AI put there owns none
				// (review 12/12)
				auto* inHand = a_actor->GetEquippedObject(left);
				auto* handWeap = inHand ? inHand->As<RE::TESObjectWEAP>() : nullptr;
				if (!handWeap || !handWeap->formEnchanting) {
					const auto av = left ? RE::ActorValue::kLeftItemCharge : RE::ActorValue::kRightItemCharge;
					auto*      owner = a_actor->AsActorValueOwner();
					if (const auto spent = a_actor->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kDamage, av); spent < 0.0f) {
						owner->RestoreActorValue(av, -spent);
					}
				}
				const RE::BGSEquipSlot* slot = nullptr;
				if (auto* dom = RE::BGSDefaultObjectManager::GetSingleton()) {
					auto* either = dom->GetObject<RE::BGSEquipSlot>(RE::DEFAULT_OBJECT::kEitherHandEquip);
					auto* own = weap->GetEquipSlot();
					slot = own && own == either ? dom->GetObject<RE::BGSEquipSlot>(left ? RE::DEFAULT_OBJECT::kLeftHandEquip : RE::DEFAULT_OBJECT::kRightHandEquip) : own;
				}
				RE::ActorEquipManager::GetSingleton()->EquipObject(a_actor, weap, xl, 1, slot, true, false, false, false);
			}
			return true;
		}
	}

	bool Register(RE::BSScript::IVirtualMachine* a_vm)
	{
		a_vm->RegisterFunction("TakeSoul", kScript, TakeSoul);              // the bag, and removes a gem: on the main thread
		a_vm->RegisterFunction("FilledGemCount", kScript, FilledGemCount);  // the bag: on the main thread
		a_vm->RegisterFunction("SetWornCharge", kScript, SetWornCharge);    // the worn item's extra data: on the main thread
		a_vm->RegisterFunction("CarriedChargeRoom", kScript, CarriedChargeRoom);  // the inventory's extra data: on the main thread
		a_vm->RegisterFunction("AddCarriedCharge", kScript, AddCarriedCharge);    // the inventory's extra data: on the main thread
		a_vm->RegisterFunction("ArmorMargin", kScript, ArmorMargin);  // the worn gear: on the main thread
		a_vm->RegisterFunction("SurelyWorseForAll", kScript, SurelyWorseForAll);
		a_vm->RegisterFunction("CorpseItemCodes", kScript, CorpseItemCodes);
		a_vm->RegisterFunction("SaleCandidates", kScript, SaleCandidates);  // the bag: on the main thread
		a_vm->RegisterFunction("WeaponSurelyWorse", kScript, WeaponSurelyWorse);
		a_vm->RegisterFunction("AshPileOf", kScript, AshPileOf);                    // the body's extra data: on the main thread
		a_vm->RegisterFunction("DroppedWeaponsNear", kScript, DroppedWeaponsNear);  // the cells' references: on the main thread
		a_vm->RegisterFunction("InHealCircle", kScript, InHealCircle);  // the cells' references: on the main thread
		return true;
	}
}
