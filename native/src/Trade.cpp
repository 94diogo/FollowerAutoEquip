#include "PCH.h"

#include "Trade.h"

#include "Combat.h"

#include <atomic>
#include <chrono>
#include <optional>
#ifdef GetObject
#	undef GetObject
#endif
#include <string>
#include <vector>

// DLL item 11 (the author, 29/11: "faça exatamente como o follower equipe control faz para evitar erros"; 02/12: "faça",
// then "Terminar o item 11"): the click in the trade window. With FAE's gift key held (the MCM's key, Ctrl and LT by
// default), a weapon or an armor piece on the follower's side of the trade no longer goes to the player: the follower puts
// it on, kept as a gift (FAE never swaps it), or takes it off if it was on (and FAE no longer puts it on by itself). Without
// the key, or on the player's side, the trade works as always (the gift key on the player's side still hands the piece
// over, as in 2.12). With Follower Equip Control loaded nothing changes: its own click is the one the player installed.
//
// How (as Follower Equip Control does in SkyUI's menu, without its engine detour):
// - a left click (or Activate) on the follower's side reaches the menu's GameDelegate callback "ItemTransfer"; the DLL
//   puts its own function in that callback's place when the window opens and calls the game's own for anything else;
// - a right click goes through the menu's AttemptEquip (slot 1 the left hand): with the key held it is turned into the same
//   transfer, the left hand remembered; on a gamepad the key itself (LT) would equip through AttemptEquip and is held back,
//   and A (right hand) or X (left hand) is turned into the transfer in the menu's handleInput;
// - while the key is held the quantity slider is skipped (_quantityMinCount 0: one piece);
// - the piece is put on or taken off here, by the game's equip manager, and the window's list is refreshed at once; Papyrus
//   (FAE_Controller.OnClickEquip) then marks the gift and tells the player. The key is followed here, from the game's input
//   events (a Papyrus key event can come seconds late with a busy script engine).

namespace fae::trade
{
	namespace
	{
		constexpr auto kScript = "FAE_Native"sv;
		constexpr auto kOrigAttemptEquip = "__faeOrigAttemptEquip";
		constexpr auto kOrigHandleInput = "__faeOrigHandleInput";
		constexpr auto kOrigUpdateButtons = "__faeOrigUpdateButtons";
		constexpr auto kHintText = "$FAE_ClickHint";  // translations.tsv: "Wear/Take off", "Vestir/Tirar"...
		constexpr std::uint32_t kPadA = 276;  // SKSE gamepad codes: A the right hand, X the left one
		constexpr std::uint32_t kPadX = 278;

		std::atomic<std::int32_t> g_kbKey{ 29 };   // DirectX scan code (Left Ctrl)
		std::atomic<std::int32_t> g_padKey{ 280 }; // SKSE gamepad code (LT)
		std::atomic<bool>         g_kbHeld{ false };
		std::atomic<bool>         g_padHeld{ false };
		std::atomic<std::int64_t> g_kbUpAt{ 0 };   // when the key was let go (ms), for the short grace below
		std::atomic<std::int64_t> g_padUpAt{ 0 };
		std::atomic<bool>         g_on{ false };      // Papyrus told the keys (the mod on)
		std::atomic<bool>         g_leftHand{ false };  // the next click is for the left hand (right click, X)

		RE::FxDelegateHandler::CallbackFn* g_original = nullptr;
		std::optional<double>              g_quantityMin;  // SkyUI's _quantityMinCount while the key holds it at 0

		bool FecLoaded()
		{
			static const bool loaded = ::GetModuleHandleW(L"FollowerEquipControl.dll") != nullptr;
			return loaded;
		}

		// SKSE's gamepad codes (266-281) as the game's XInput button ids
		std::uint32_t PadId(std::int32_t a_skse)
		{
			static constexpr std::uint32_t ids[] = { 0x0001, 0x0002, 0x0004, 0x0008, 0x0010, 0x0020, 0x0040, 0x0080,
				0x0100, 0x0200, 0x1000, 0x2000, 0x4000, 0x8000, 0x0009, 0x000A };
			const auto i = a_skse - 266;
			return i >= 0 && i < 16 ? ids[i] : 0xFFFFFFFF;
		}

		// the key as the game's input events left it (a key-up lost to alt-tab is cleared when the trade window closes; the
		// keyboard's live state was tried in test 02/12 and dropped: a quick Ctrl+Enter let go of Ctrl before the click ran)
		std::int64_t NowMs()
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		// (test 02/12: Ctrl+Enter sent together reached the window after Ctrl's key-up) let go less than 250 ms ago still counts
		bool KbHeld()
		{
			return g_kbHeld.load() || NowMs() - g_kbUpAt.load() < 250;
		}

		bool PadHeld()
		{
			return g_padHeld.load() || NowMs() - g_padUpAt.load() < 250;
		}

		bool KeyHeld()
		{
			return KbHeld() || PadHeld();
		}

		RE::GPtr<RE::ContainerMenu> Menu()
		{
			auto* ui = RE::UI::GetSingleton();
			return ui ? ui->GetMenu<RE::ContainerMenu>() : nullptr;
		}

		// the trade's follower when a click with the key is FAE's: a follower's trade, a living teammate FAE looks after
		RE::Actor* TradeTarget(const char*& a_why)
		{
			if (!g_on.load()) {
				a_why = "the click is off: the mod off, or no keys told yet";
				return nullptr;
			}
			if (RE::ContainerMenu::GetContainerMode() != RE::ContainerMenu::ContainerMode::kNPCMode) {
				a_why = "not a follower's trade";
				return nullptr;
			}
			auto  ref = RE::TESObjectREFR::LookupByHandle(RE::ContainerMenu::GetTargetRefHandle());
			auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
			if (!actor || actor->IsDead() || !actor->IsPlayerTeammate()) {
				a_why = "not a living teammate";
				return nullptr;
			}
			if (!fae::combat::IsMember(actor->GetFormID())) {
				a_why = "not a member FAE looks after";
				return nullptr;
			}
			return actor;
		}

		RE::TESBoundObject* SelectedPiece(RE::ContainerMenu* a_menu)
		{
			auto* list = a_menu ? a_menu->GetRuntimeData().itemList : nullptr;
			auto* item = list ? list->GetSelectedItem() : nullptr;
			auto* entry = item ? item->data.objDesc : nullptr;
			auto* obj = entry ? entry->GetObject() : nullptr;
			if (!obj || !(obj->Is(RE::FormType::Weapon) || obj->Is(RE::FormType::Armor)) || !obj->GetPlayable()) {
				return nullptr;
			}
			const char* name = obj->GetName();
			return name && *name ? obj : nullptr;
		}

		bool ViewingFollowerSide(RE::GFxValue& a_root)
		{
			RE::GFxValue result;
			return a_root.Invoke("isViewingContainer", std::addressof(result), nullptr, 0) && result.IsBool() && result.GetBool();
		}

		std::vector<RE::TESObjectARMO*> Worn(RE::Actor* a_actor)
		{
			std::vector<RE::TESObjectARMO*> worn;
			for (auto& [item, data] : a_actor->GetInventory()) {
				auto* ar = item ? item->As<RE::TESObjectARMO>() : nullptr;
				if (ar && data.first > 0 && data.second && data.second->IsWorn()) {
					worn.push_back(ar);
				}
			}
			return worn;
		}

		// FAE_Controller.BaresBody: a piece that isn't for the body would push off the body piece it shares a slot with
		bool BaresBody(const std::vector<RE::TESObjectARMO*>& a_worn, RE::TESObjectARMO* a_piece)
		{
			const auto mask = a_piece->GetSlotMask().underlying();
			if ((mask & 0x4) != 0) {
				return false;
			}
			for (auto* w : a_worn) {
				const auto wm = w->GetSlotMask().underlying();
				if (w != a_piece && (wm & 0x4) != 0 && (wm & mask) != 0) {
					return true;
				}
			}
			return false;
		}

		const RE::BGSEquipSlot* DefaultSlot(RE::DEFAULT_OBJECT a_which)
		{
			auto* dom = RE::BGSDefaultObjectManager::GetSingleton();
			return dom ? dom->GetObject<RE::BGSEquipSlot>(a_which) : nullptr;
		}

		const RE::BGSEquipSlot* HandSlot(bool a_left)
		{
			return DefaultSlot(a_left ? RE::DEFAULT_OBJECT::kLeftHandEquip : RE::DEFAULT_OBJECT::kRightHandEquip);
		}

		// (review 2.14) a hand is chosen only for a weapon either hand may hold; a two-handed one, a bow or a crossbow keeps
		// its own slot
		const RE::BGSEquipSlot* SlotFor(RE::TESObjectWEAP* a_weapon, bool a_left)
		{
			auto* own = a_weapon->GetEquipSlot();
			return own && own == DefaultSlot(RE::DEFAULT_OBJECT::kEitherHandEquip) ? HandSlot(a_left) : own;
		}

		// 1 put on, 0 taken off, 2 kept in the pack (on, it would leave the body bare), 3 refused by the game (it didn't go on)
		std::int32_t PutOnOrOff(RE::Actor* a_actor, RE::TESBoundObject* a_piece, bool a_left)
		{
			auto* mgr = RE::ActorEquipManager::GetSingleton();
			if (auto* weapon = a_piece->As<RE::TESObjectWEAP>()) {
				const bool inRight = a_actor->GetEquippedObject(false) == weapon;
				const bool inLeft = a_actor->GetEquippedObject(true) == weapon;
				if (inRight || inLeft) {
					if (inLeft) {  // (review 2.14) off both hands when it is in both
						mgr->UnequipObject(a_actor, weapon, nullptr, 1, HandSlot(true), false, false, true, true);
					}
					if (inRight) {
						mgr->UnequipObject(a_actor, weapon, nullptr, 1, HandSlot(false), false, false, true, true);
					}
					return 0;
				}
				mgr->EquipObject(a_actor, weapon, nullptr, 1, SlotFor(weapon, a_left), false, false, true, true);
				return a_actor->GetEquippedObject(false) == weapon || a_actor->GetEquippedObject(true) == weapon ? 1 : 3;
			}
			auto*      armor = a_piece->As<RE::TESObjectARMO>();
			const auto worn = Worn(a_actor);
			if (std::ranges::find(worn, armor) != worn.end()) {
				mgr->UnequipObject(a_actor, armor, nullptr, 1, nullptr, false, false, true, true);
				return 0;
			}
			if (BaresBody(worn, armor)) {
				return 2;
			}
			mgr->EquipObject(a_actor, armor, nullptr, 1, nullptr, false, false, true, true);
			const auto after = Worn(a_actor);
			return std::ranges::find(after, armor) != after.end() ? 1 : 3;
		}

		void TellPapyrus(RE::Actor* a_actor, RE::TESBoundObject* a_piece, std::int32_t a_action)
		{
			const auto actorID = a_actor->GetFormID();
			const auto pieceID = static_cast<std::int32_t>(a_piece->GetFormID());
			SKSE::GetTaskInterface()->AddTask([actorID, pieceID, a_action]() {
				if (auto* who = RE::TESForm::LookupByID<RE::Actor>(actorID)) {
					const auto             arg = std::to_string(pieceID);
					SKSE::ModCallbackEvent ev{ "FAE_ClickEquip"sv, RE::BSFixedString(arg.c_str()), static_cast<float>(a_action), who };
					if (auto* src = SKSE::GetModCallbackEventSource()) {
						src->SendEvent(std::addressof(ev));
					}
				}
			});
		}

		void ItemTransfer(const RE::FxDelegateArgs& a_args)
		{
			const bool left = g_leftHand.exchange(false);
			if (KeyHeld()) {
				const char* why = nullptr;
				auto*       actor = TradeTarget(why);
				auto        menu = Menu();
				if (actor && (a_args.GetArgCount() < 2 || !a_args[1].IsBool() || !a_args[1].GetBool())) {
					actor = nullptr;
					why = "the player's side";
				}
				auto* piece = actor ? SelectedPiece(menu.get()) : nullptr;
				if (actor && !piece) {
					why = "not a weapon or armor piece with a name";
				}
				if (piece) {
					const auto action = PutOnOrOff(actor, piece, left);
					spdlog::info("trade click: {:08X} {} {} {} ({} hand)", actor->GetFormID(), actor->GetName(),
						action == 1 ? "puts on" : action == 0 ? "takes off" : action == 2 ? "keeps in the pack" : "could not put on", piece->GetName(), left ? "left" : "right");
					if (action == 0 && piece->Is(RE::FormType::Armor)) {
						fae::combat::ForgetStowed(actor->GetFormID(), piece->GetFormID());  // (review) a helmet taken off stays off
					}
					// (review 2.14, as Follower Equip Control) the window shows the change: both sides, once the click is done
					const auto actorID = actor->GetFormID();
					SKSE::GetTaskInterface()->AddTask([actorID]() {
						auto  m = Menu();
						auto* list = m ? m->GetRuntimeData().itemList : nullptr;
						auto* who = RE::TESForm::LookupByID<RE::Actor>(actorID);
						if (list && who) {
							list->Update(who);
							list->Update(RE::PlayerCharacter::GetSingleton());
						}
					});
					if (action != 3) {
						TellPapyrus(actor, piece, action);
					}
					return;  // the piece stays with the follower
				}
				if (why) {
					spdlog::info("trade click: key held, left to the game ({})", why);  // (test 02/12) why a click wasn't FAE's
				}
			}
			if (g_original) {
				g_original(a_args);
			}
		}

		// the root's AttemptEquip (a right click, or a gamepad's hand key) while the key is held on the follower's side
		class AttemptEquipHandler final : public RE::GFxFunctionHandler
		{
		public:
			void Call(Params& a_params) override
			{
				auto menu = Menu();
				if (menu && KeyHeld()) {
					const char* why = nullptr;
					auto&       root = menu->GetRuntimeData().root;
					if (TradeTarget(why) && root.IsObject() && ViewingFollowerSide(root)) {
						if (PadHeld()) {
							return;  // the gamepad's gift key (LT) would equip the piece on the player: A or X choose the hand
						}
						// (review 2.14) SkyUI's own checks first: the list shown and taking input, the mouse on the selected row
						RE::GFxValue ok, sel;
						RE::GFxValue overList(a_params.argCount >= 2 && a_params.args[1].IsBool() ? a_params.args[1].GetBool() : true);  // (review) the engine's own
						root.Invoke("shouldProcessItemsListInput", std::addressof(ok), std::addressof(overList), 1);
						root.Invoke("confirmSelectedEntry", std::addressof(sel), nullptr, 0);
						if (ok.IsBool() && ok.GetBool() && sel.IsBool() && sel.GetBool()) {
							g_leftHand = a_params.argCount >= 1 && a_params.args[0].IsNumber() && static_cast<int>(a_params.args[0].GetNumber()) == 1;
							root.SetMember("_equipHand", RE::GFxValue());
							root.Invoke("startItemTransfer", nullptr, nullptr, 0);
							g_leftHand = false;  // (review 2.14) used by now, or the transfer didn't happen
						}
						return;
					}
				}
				if (a_params.thisPtr && a_params.thisPtr->IsObject()) {
					a_params.thisPtr->Invoke(kOrigAttemptEquip, a_params.retVal, a_params.args, a_params.argCount);
				}
			}
		};

		// the root's handleInput: with the gamepad's key held on the follower's side, A (right hand) or X (left hand) is
		// the transfer FAE takes (as Follower Equip Control's gamepad hook)
		class HandleInputHandler final : public RE::GFxFunctionHandler
		{
		public:
			void Call(Params& a_params) override
			{
				auto menu = Menu();
				if (menu && PadHeld() && a_params.argCount >= 1 && (a_params.args[0].IsObject() || a_params.args[0].IsDisplayObject())) {
					auto&        root = menu->GetRuntimeData().root;
					RE::GFxValue value, code;
					a_params.args[0].GetMember("value", std::addressof(value));
					a_params.args[0].GetMember("skseKeycode", std::addressof(code));
					const bool down = !value.IsString() || std::string_view(value.GetString()) == "keyDown";
					const auto key = code.IsNumber() ? static_cast<std::uint32_t>(code.GetNumber()) : 0u;
					const char* whyNot = nullptr;
					if (!down && (key == kPadA || key == kPadX) && root.IsObject() && TradeTarget(whyNot) && ViewingFollowerSide(root) && SelectedPiece(menu.get())) {
						if (a_params.retVal) {  // (review 2.14) A held or let go is not a second click
							a_params.retVal->SetBoolean(true);
						}
						return;
					}
					const char* why = nullptr;
					RE::GFxValue ok;
					RE::GFxValue noMouse(false);
					if (down && (key == kPadA || key == kPadX) && root.IsObject()) {
						root.Invoke("shouldProcessItemsListInput", std::addressof(ok), std::addressof(noMouse), 1);
					}
					if (down && (key == kPadA || key == kPadX) && ok.IsBool() && ok.GetBool() && TradeTarget(why) && ViewingFollowerSide(root) && SelectedPiece(menu.get())) {
						g_leftHand = key == kPadX;
						root.SetMember("_equipHand", RE::GFxValue());
						root.Invoke("startItemTransfer", nullptr, nullptr, 0);
						g_leftHand = false;
						if (a_params.retVal) {
							a_params.retVal->SetBoolean(true);
						}
						return;
					}
				}
				if (a_params.thisPtr && a_params.thisPtr->IsObject()) {
					a_params.thisPtr->Invoke(kOrigHandleInput, a_params.retVal, a_params.args, a_params.argCount);
				}
			}
		};

		// (the author 02/12: "mostrar na janela de troca, igual ao Follower Equip Control, a tecla e o texto") SkyUI's bottom
		// bar gets a button with the gift key and "Wear/Take off" while a weapon or armor piece is selected on the side of a
		// follower FAE looks after; it is added each time SkyUI rebuilds the bar (as Follower Equip Control's indicator)
		void QuantityFollowsKey();  // below

		void AddHint(RE::ContainerMenu* a_menu)
		{
			auto& root = a_menu->GetRuntimeData().root;
			auto* view = a_menu->uiMovie.get();
			RE::GFxValue nav, buttons, platform;
			if (!view || !root.IsObject() || !root.GetMember("navPanel", std::addressof(nav)) || !nav.IsObject()) {
				return;
			}
			const char* why = nullptr;
			if (!TradeTarget(why) || !ViewingFollowerSide(root) || !SelectedPiece(a_menu)) {
				return;
			}
			if (nav.GetMember("buttons", std::addressof(buttons)) && buttons.IsArray()) {
				for (std::uint32_t i = 0; i < buttons.GetArraySize(); ++i) {
					RE::GFxValue btn, label, raw;
					if (!buttons.GetElement(i, std::addressof(btn)) || !btn.IsObject()) {
						continue;
					}
					btn.GetMember("label", std::addressof(label));
					btn.GetMember("_label", std::addressof(raw));  // (review 2.14) the plain field too, if the getter isn't there
					if ((label.IsString() && std::string_view(label.GetString()) == kHintText) || (raw.IsString() && std::string_view(raw.GetString()) == kHintText)) {
						return;  // already there
					}
				}
			}
			const bool pc = !root.GetMember("_platform", std::addressof(platform)) || !platform.IsNumber() || platform.GetNumber() == 0.0;
			const auto key = pc ? g_kbKey.load() : g_padKey.load();
			if (key <= 0) {
				return;
			}
			RE::GFxValue controls, button;
			view->CreateObject(std::addressof(controls));
			controls.SetMember("keyCode", RE::GFxValue(static_cast<double>(key)));
			view->CreateObject(std::addressof(button));
			button.SetMember("text", RE::GFxValue(kHintText));
			button.SetMember("controls", controls);
			RE::GFxValue arg[1]{ button };
			nav.Invoke("addButton", nullptr, arg, 1);
		}

		class UpdateButtonsHandler final : public RE::GFxFunctionHandler
		{
		public:
			void Call(Params& a_params) override
			{
				thread_local bool inside = false;
				if (!inside) {
					inside = true;
					if (auto menu = Menu()) {
						AddHint(menu.get());
						QuantityFollowsKey();  // the selection may have changed
					}
					inside = false;
				}
				if (a_params.thisPtr && a_params.thisPtr->IsObject()) {
					a_params.thisPtr->Invoke(kOrigUpdateButtons, a_params.retVal, a_params.args, a_params.argCount);
				}
			}
		};

		template <class H>
		H* Handler()
		{
			static H* h = [] {
				auto* n = new H();
				n->AddRef();
				return n;
			}();
			return h;
		}

		void HookRootFunction(RE::ContainerMenu* a_menu, const char* a_name, const char* a_keep, RE::GFxFunctionHandler* a_handler)
		{
			auto& root = a_menu->GetRuntimeData().root;
			auto* view = a_menu->uiMovie.get();
			if (!root.IsObject() || !view) {
				spdlog::info("trade click: the window's {} not reachable yet", a_name);
				return;
			}
			RE::GFxValue kept;
			if (root.GetMember(a_keep, std::addressof(kept)) && !kept.IsUndefined()) {
				return;  // already FAE's in this window
			}
			RE::GFxValue original;
			if (!root.GetMember(a_name, std::addressof(original)) || !(original.IsObject() || original.IsDisplayObject())) {
				spdlog::info("trade click: the window has no {} (not SkyUI's)", a_name);
				return;
			}
			root.SetMember(a_keep, original);
			RE::GFxValue fn;
			view->CreateFunction(std::addressof(fn), a_handler);
			if (!root.SetMember(a_name, fn)) {
				spdlog::info("trade click: the window's {} could not be replaced", a_name);
			}
		}

		// the bottom bar's updateButtons (SkyUI's navPanel), for the hint
		void HookNavButtons(RE::ContainerMenu* a_menu)
		{
			auto& root = a_menu->GetRuntimeData().root;
			auto* view = a_menu->uiMovie.get();
			RE::GFxValue nav, kept, original;
			if (!view || !root.IsObject() || !root.GetMember("navPanel", std::addressof(nav)) || !nav.IsObject()) {
				spdlog::info("trade click: no SkyUI bottom bar for the hint");
				return;
			}
			if (nav.GetMember(kOrigUpdateButtons, std::addressof(kept)) && !kept.IsUndefined()) {
				return;
			}
			if (!nav.GetMember("updateButtons", std::addressof(original)) || !(original.IsObject() || original.IsDisplayObject())) {
				spdlog::info("trade click: the bottom bar has no updateButtons (not SkyUI's)");
				return;
			}
			nav.SetMember(kOrigUpdateButtons, original);
			RE::GFxValue fn;
			view->CreateFunction(std::addressof(fn), Handler<UpdateButtonsHandler>());
			nav.SetMember("updateButtons", fn);
			RE::GFxValue instant[1]{ RE::GFxValue(true) };
			nav.Invoke("updateButtons", nullptr, instant, 1);  // (review 2.14) a row SkyUI selected before the hook gets the hint now
		}

		void HookMenu()
		{
			auto  menu = Menu();
			auto* fx = menu ? menu->fxDelegate.get() : nullptr;
			if (!fx) {
				return;
			}
			auto* defn = fx->callbacks.Get(RE::GString("ItemTransfer"));
			if (!defn || !defn->callback || defn->callback == ItemTransfer) {
				return;
			}
			if (!g_original) {
				g_original = defn->callback;
				spdlog::info("trade click: the trade window's ItemTransfer, AttemptEquip and handleInput are FAE's while the gift key is held");
			}
			if (defn->callback == g_original) {
				defn->callback = ItemTransfer;
			}
			HookRootFunction(menu.get(), "AttemptEquip", kOrigAttemptEquip, Handler<AttemptEquipHandler>());
			HookRootFunction(menu.get(), "handleInput", kOrigHandleInput, Handler<HandleInputHandler>());
			HookNavButtons(menu.get());
		}

		// while the key is held in a follower's trade, SkyUI's quantity slider is skipped (one piece); back when let go
		void QuantityFollowsKey()
		{
			SKSE::GetTaskInterface()->AddUITask([] {
				auto menu = Menu();
				if (!menu) {
					g_quantityMin.reset();
					return;
				}
				auto&       root = menu->GetRuntimeData().root;
				const char* why = nullptr;
				// (review 2.14) only for a weapon or armor piece selected on the follower's side: stacks of anything else, and the
				// hand-over on the player's side, keep SkyUI's slider
				const bool  hold = (g_kbHeld.load() || g_padHeld.load()) && TradeTarget(why) != nullptr && root.IsObject() && ViewingFollowerSide(root) && SelectedPiece(menu.get());
				RE::GFxValue cur;
				if (!root.IsObject() || !root.GetMember("_quantityMinCount", std::addressof(cur)) || !cur.IsNumber()) {
					return;
				}
				if (hold && !g_quantityMin) {
					g_quantityMin = cur.GetNumber();
					root.SetMember("_quantityMinCount", RE::GFxValue(0.0));
				} else if (!hold && g_quantityMin) {
					root.SetMember("_quantityMinCount", RE::GFxValue(*g_quantityMin));
					g_quantityMin.reset();
				}
			});
		}

		class Sinks :
			public RE::BSTEventSink<RE::MenuOpenCloseEvent>,
			public RE::BSTEventSink<RE::InputEvent*>
		{
		public:
			static Sinks* Get()
			{
				static Sinks sinks;
				return std::addressof(sinks);
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (a_event && a_event->menuName == RE::ContainerMenu::MENU_NAME) {
					if (a_event->opening) {
						g_quantityMin.reset();
						SKSE::GetTaskInterface()->AddUITask([] { HookMenu(); });  // (review 2.14) on the interface's own turn
						if (KeyHeld()) {
							QuantityFollowsKey();
						}
					} else {
						g_kbHeld = false;  // a key let go in another window is never left held
						g_padHeld = false;
						g_kbUpAt = 0;
						g_padUpAt = 0;
						g_leftHand = false;
						g_quantityMin.reset();
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
			{
				if (!a_event) {
					return RE::BSEventNotifyControl::kContinue;
				}
				const bool before = g_kbHeld.load() || g_padHeld.load();
				for (auto* e = *a_event; e; e = e->next) {
					auto* b = e->AsButtonEvent();
					if (!b) {
						continue;
					}
					const auto id = b->GetIDCode();
					const bool down = b->IsPressed();
					switch (b->GetDevice()) {
					case RE::INPUT_DEVICE::kKeyboard:
						if (static_cast<std::int32_t>(id) == g_kbKey.load()) {
							if (g_kbHeld.load() && !down) {
								g_kbUpAt = NowMs();
							}
							g_kbHeld = down;
						}
						break;
					case RE::INPUT_DEVICE::kGamepad:
						if (id == PadId(g_padKey.load())) {
							if (g_padHeld.load() && !down) {
								g_padUpAt = NowMs();
							}
							g_padHeld = down;
						}
						break;
					default:
						break;
					}
				}
				if ((g_kbHeld.load() || g_padHeld.load()) != before) {
					QuantityFollowsKey();
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		// FAE_MCM.RegisterGiftKeys: the gift keys (0 or less: none) and the click on (the mod on)
		void SetGiftKeys(RE::StaticFunctionTag*, std::int32_t a_kb, std::int32_t a_pad, bool a_on)
		{
			g_kbKey = a_kb;
			g_padKey = a_pad;
			g_kbHeld = false;
			g_padHeld = false;
			g_on = a_on && !FecLoaded();
		}

		// the click is FAE's (False with Follower Equip Control loaded: its click stays)
		bool ClickEquipOn(RE::StaticFunctionTag*)
		{
			return !FecLoaded();
		}
	}

	void RegisterSinks()
	{
		if (FecLoaded()) {
			spdlog::info("trade click: Follower Equip Control loaded, its click is left as it is");
			return;
		}
		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(Sinks::Get());
		}
		if (auto* input = RE::BSInputDeviceManager::GetSingleton()) {
			input->AddEventSink<RE::InputEvent*>(Sinks::Get());
		}
		spdlog::info("trade click: the trade window and the gift key watched");
	}

	bool Register(RE::BSScript::IVirtualMachine* a_vm)
	{
		a_vm->RegisterFunction("SetGiftKeys", kScript, SetGiftKeys, true);  // atomics only
		a_vm->RegisterFunction("ClickEquipOn", kScript, ClickEquipOn, true);
		return true;
	}
}
