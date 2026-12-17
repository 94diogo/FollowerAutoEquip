#include "RealCast.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>

#undef GetObject

// The way in is the engine's own request to a hand's caster (the call beneath the player's press and the combat AI's
// casts), RelocationID 33623 (SE) / 34401 (AE): caster, item, target, a flag the callers pass clear.

namespace fae::realcast
{
    namespace
    {
        constexpr double kPlaceSeconds = 2.5;   // the lent spell shows in the hand (an AI cast in that hand ends first)
        constexpr double kSettleSeconds = 0.6;  // the hand's equip animation ends before the request
        constexpr double kBeginSeconds = 1.5;   // the caster takes the request (asked again each step)
        constexpr double kChargeSlack = 2.5;    // past the spell's own charge time
        constexpr double kFireSeconds = 2.0;    // the spell leaves the hand after the release
        constexpr int    kTickMs = 50;

        enum class Step
        {
            kLend,
            kPlace,
            kBegin,
            kCharge,
            kFire,
        };

        const char* StepName(Step s)
        {
            switch (s) {
            case Step::kLend:
                return "lend";
            case Step::kPlace:
                return "place";
            case Step::kBegin:
                return "begin";
            case Step::kCharge:
                return "charge";
            default:
                return "fire";
            }
        }

        struct Run
        {
            RE::ActorHandle     actor;
            RE::FormID          actorId = 0;
            RE::SpellItem*      spell = nullptr;
            RE::ObjectRefHandle target;
            bool                left = true;  // the hand used
            Step                step = Step::kLend;
            double              start = 0.0;
            double              stepAt = 0.0;
            // what the hand held before
            RE::TESForm*        before = nullptr;
            RE::TESObjectWEAP*  twoHanded = nullptr;  // a bow or a two-handed weapon leaves both hands
            RE::TESObjectARMO*  shield = nullptr;     // (left hand only)
            bool                lent = false;
            bool                drew = false;
            bool                fired = false;      // the cast event for our spell came
            bool                requested = false;  // our own cast was asked (an AI cast before that is not ours)
            int                 highest = 0;        // the caster state reached (log)
            double              equipAt = 0.0;      // the last time the spell was put in the hand
        };

        std::recursive_mutex g_lock;  // the cast event may come off the main thread
        std::vector<Run>     g_runs;
        // who has a run in flight, for Busy(): its own small lock, never held across an engine call (the AI scores ask
        // it while the step may be inside an equip or a cast under g_lock)
        std::mutex              g_busyLock;
        std::vector<RE::FormID> g_busy;
        // (review) the cast events: queued under their own small lock and read by the step, so the event's sender (which
        // may hold its source's lock, on any thread) never waits for g_lock while a step is inside an engine call
        std::mutex                                       g_castLock;
        std::vector<std::pair<RE::FormID, RE::FormID>>  g_castsSeen;  // actor, spell
        bool                                             g_applyNow = false;  // the save: equips applied at once
        std::atomic<int>        g_count{ 0 };
        std::atomic<bool>       g_pending{ false };
        std::atomic<bool>       g_threadOn{ false };
        double                  g_now = 0.0;  // seconds of unpaused game, counted by the steps

        void SetBusy(RE::FormID a_id, bool a_on)
        {
            std::scoped_lock l(g_busyLock);
            std::erase(g_busy, a_id);
            if (a_on) {
                g_busy.push_back(a_id);
            }
        }

        const RE::BGSEquipSlot* Slot(bool a_left)
        {
            auto* dom = RE::BGSDefaultObjectManager::GetSingleton();
            return dom ? dom->GetObject<RE::BGSEquipSlot>(a_left ? RE::DEFAULT_OBJECT::kLeftHandEquip : RE::DEFAULT_OBJECT::kRightHandEquip) : nullptr;
        }

        RE::MagicCaster* Caster(RE::Actor* a, bool a_left)
        {
            return a ? a->GetMagicCaster(a_left ? RE::MagicSystem::CastingSource::kLeftHand : RE::MagicSystem::CastingSource::kRightHand) : nullptr;
        }

        bool Request(RE::MagicCaster* a_caster, RE::MagicItem* a_item, RE::TESObjectREFR* a_target)
        {
            if (a_item->GetDelivery() == RE::MagicSystem::Delivery::kSelf) {
                a_target = a_caster ? a_caster->GetCasterAsActor() : a_target;  // a self spell: the caster is the target
            }
            using Fn = bool(RE::MagicCaster*, RE::MagicItem*, RE::TESObjectREFR*, bool);
            static REL::Relocation<Fn*> fn{ RELOCATION_ID(33623, 34401) };
            return fn(a_caster, a_item, a_target, false);
        }

        bool Has(RE::Actor* a, RE::TESBoundObject* o)
        {
            if (!a || !o) {
                return false;
            }
            const auto counts = a->GetInventoryCounts([o](RE::TESBoundObject& b) { return &b == o; });
            const auto it = counts.find(o);
            return it != counts.end() && it->second > 0;
        }

        bool Idle(const RE::MagicCaster* c)
        {
            return c && !c->currentSpell && c->state.get() == RE::MagicCaster::State::kNone;
        }

        RE::TESObjectWEAP* BothHands(RE::Actor* a)
        {
            if (auto* rw = a->GetEquippedObject(false); rw) {
                if (auto* w = rw->As<RE::TESObjectWEAP>(); w && (w->IsBow() || w->IsCrossbow() || w->IsTwoHandedSword() || w->IsTwoHandedAxe())) {
                    return w;
                }
            }
            return nullptr;
        }

        RE::TESObjectARMO* WornShield(RE::Actor* a)
        {
            auto* s = a->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kShield);
            return s && s->IsShield() ? s : nullptr;
        }

        void Lend(RE::Actor* a, Run& r)
        {
            r.before = a->GetEquippedObject(r.left);
            r.twoHanded = BothHands(a);
            if (r.twoHanded && r.before == r.twoHanded) {
                r.before = nullptr;
            }
            if (r.left) {
                r.shield = WornShield(a);
            }
            if (auto* mgr = RE::ActorEquipManager::GetSingleton()) {
                mgr->EquipSpell(a, r.spell, Slot(r.left));
                r.lent = true;
                r.equipAt = g_now;
            }
        }

        // the hand back: the shield, the spell or the weapon it held; our spell never stays in the hand
        void Restore(RE::Actor* a, Run& r)
        {
            auto* mgr = RE::ActorEquipManager::GetSingleton();
            if (!a || !mgr || !r.lent) {
                return;
            }
            r.lent = false;
            const bool now = g_applyNow;
            if (r.twoHanded && Has(a, r.twoHanded)) {
                mgr->EquipObject(a, r.twoHanded, nullptr, 1, nullptr, false, false, false, now);
            } else if (r.shield && Has(a, r.shield)) {
                mgr->EquipObject(a, r.shield, nullptr, 1, nullptr, false, false, false, now);
            } else if (auto* sp = r.before ? r.before->As<RE::SpellItem>() : nullptr) {
                mgr->EquipSpell(a, sp, Slot(r.left));
            } else if (auto* w = r.before ? r.before->As<RE::TESObjectWEAP>() : nullptr; w && Has(a, w)) {
                mgr->EquipObject(a, w, nullptr, 1, Slot(r.left), false, false, false, now);
            } else if (auto* torch = r.before ? r.before->As<RE::TESObjectLIGH>() : nullptr; torch && Has(a, torch)) {
                mgr->EquipObject(a, torch, nullptr, 1, nullptr, false, false, false, now);  // (review) the torch back too
            }
            // whatever happened above (an empty hand, a torch, a weapon no longer in the bag): our spell never stays
            // in either hand, or the AI keeps casting it
            if (a->GetEquippedObject(r.left) == r.spell || a->GetEquippedObject(!r.left) == r.spell) {
                a->DeselectSpell(r.spell);
            }
        }

        void Finish(RE::Actor* a, Run& r, const char* a_why)
        {
            if (a) {
                if (auto* c = Caster(a, r.left); c && !Idle(c) && !r.fired) {
                    c->InterruptCast(false);
                }
                Restore(a, r);
                // (review) the cast did not happen: the spell's hit glow still plays on the patient, as the script's did
                if (!r.fired && r.spell && !r.spell->effects.empty() && r.spell->effects[0] && r.spell->effects[0]->baseEffect) {
                    if (auto* glow = r.spell->effects[0]->baseEffect->data.effectShader) {
                        auto  tp = r.target.get();
                        auto* t = tp ? tp.get() : a;
                        if (t && t->Is3DLoaded()) {
                            t->ApplyEffectShader(glow, 1.5F);
                        }
                    }
                }
                auto* now = a->GetEquippedObject(r.left);
                spdlog::info("realcast: {} {} hand had {}, holds {}", a->GetDisplayFullName(), r.left ? "left" : "right",
                    r.shield ? r.shield->GetName() : (r.before ? r.before->GetName() : (r.twoHanded ? r.twoHanded->GetName() : "nothing")),
                    now ? now->GetName() : "nothing");
                if (r.drew && !a->IsInCombat()) {
                    a->DrawWeaponMagicHands(false);
                }
            }
            spdlog::info("realcast: {} {} {} after {:.1f} s ({}; at {}, caster state {})", a ? a->GetDisplayFullName() : "?",
                r.spell ? r.spell->GetName() : "?", r.fired ? "cast" : "not cast", g_now - r.start, a_why, StepName(r.step), r.highest);
        }

        // an aimed spell leaves the hand the way the caster faces: turn to the target and look at its chest
        void Face(RE::Actor* a, Run& r)
        {
            auto  ptr = r.target.get();
            auto* t = ptr.get();
            if (!t || t == a) {
                return;
            }
            const auto from = a->GetPosition();
            auto       to = t->GetPosition();
            a->SetHeading(std::atan2(to.x - from.x, to.y - from.y));
            to.z += t->GetHeight() * 0.7F;
            if (auto* proc = a->GetActorRuntimeData().currentProcess) {
                proc->SetHeadtrackTarget(a, to);
            }
        }

        // the cast events queued by OnCastEvent marked on their runs (under g_lock; g_castLock taken inside it, never the
        // other way round). Asked at each step and again before a run is called over, so a cast that came from another
        // thread a moment ago is never read as a failure
        void DrainSeen()
        {
            std::vector<std::pair<RE::FormID, RE::FormID>> seen;
            {
                std::scoped_lock c(g_castLock);
                seen.swap(g_castsSeen);
            }
            for (const auto& [actorId, spellId] : seen) {
                for (auto& r : g_runs) {
                    if (r.actorId == actorId && r.spell && r.spell->GetFormID() == spellId && r.requested) {
                        r.fired = true;  // only our run lends this spell: no other cast of it
                    }
                }
            }
        }

        void Go(Run& r, Step s)
        {
            r.step = s;
            r.stepAt = g_now;
        }

        RE::TESObjectREFR* TargetOf(RE::Actor* a, Run& r)
        {
            auto* t = r.target.get().get();
            return t ? t : a;
        }

        // one step; the reason the run is over, or null while it goes on
        const char* Advance(RE::Actor* a, Run& r)
        {
            if (!a || a->IsDead() || !a->Is3DLoaded()) {
                return "the caster is dead or gone";
            }
            auto* caster = Caster(a, r.left);
            if (!caster) {
                return "no caster in that hand";
            }
            const double in = g_now - r.stepAt;
            const auto   state = caster->state.get();
            r.highest = (std::max)(r.highest, static_cast<int>(state));
            // (test 17/12: "the charge ended before Ready; caster state 6") the hand reached kCasting: the spell left it.
            // The cast event can come a frame later than the hand going back to kNone, so this state counts as the cast
            if (r.requested && state == RE::MagicCaster::State::kCasting) {
                r.fired = true;
            }
            if (r.step != Step::kLend && !r.fired) {
                Face(a, r);
            }
            switch (r.step) {
            case Step::kLend:
                Lend(a, r);
                if (!a->AsActorState()->IsWeaponDrawn()) {
                    a->DrawWeaponMagicHands(true);
                    r.drew = true;
                }
                Go(r, Step::kPlace);
                return nullptr;
            case Step::kPlace:
                if (state != RE::MagicCaster::State::kNone) {
                    return in > kPlaceSeconds + kSettleSeconds ? "the hand stayed busy" : nullptr;
                }
                if (a->GetEquippedObject(r.left) == r.spell && a->AsActorState()->IsWeaponDrawn() && in >= kSettleSeconds) {
                    r.requested = true;
                    const bool ok = Request(caster, r.spell, TargetOf(a, r));
                    spdlog::info("realcast: {} asked the {} hand for {} at {} ({})", a->GetDisplayFullName(), r.left ? "left" : "right",
                        r.spell->GetName(), TargetOf(a, r)->GetDisplayFullName(), ok ? "begun" : "turned away");
                    Go(r, Step::kBegin);
                    return nullptr;
                }
                if (g_now - r.equipAt >= 0.5) {
                    if (auto* mgr = RE::ActorEquipManager::GetSingleton()) {
                        mgr->EquipSpell(a, r.spell, Slot(r.left));  // put in again now and then (the AI may have swapped it)
                        r.equipAt = g_now;
                    }
                }
                return in > kPlaceSeconds + kSettleSeconds ? "the spell never showed in the hand" : nullptr;
            case Step::kBegin:
                if (r.fired && state != RE::MagicCaster::State::kCasting) {  // (review) the spell leaves the hand first, then the piece comes back
                    return "fired";
                }
                if (state == RE::MagicCaster::State::kReady) {
                    Go(r, Step::kCharge);
                    return Advance(a, r);
                }
                if (state != RE::MagicCaster::State::kNone) {
                    Go(r, Step::kCharge);
                    return nullptr;
                }
                if (in > kBeginSeconds) {
                    DrainSeen();
                    if (r.fired) {
                        return "fired";
                    }
                    return "the caster never began";
                }
                r.requested = true;
                Request(caster, r.spell, TargetOf(a, r));  // asked again
                return nullptr;
            case Step::kCharge:
                if (r.fired && state != RE::MagicCaster::State::kCasting) {  // (review) the spell leaves the hand first, then the piece comes back
                    return "fired";
                }
                if (state == RE::MagicCaster::State::kReady) {
                    const bool taken = RE::CombatAnimation::Execute(a,
                        r.left ? RE::CombatAnimation::ANIM::kActionLeftRelease : RE::CombatAnimation::ANIM::kActionRightRelease);
                    spdlog::info("realcast: {} released at Ready ({})", a->GetDisplayFullName(), taken ? "taken" : "turned away");
                    Go(r, Step::kFire);
                    return nullptr;
                }
                if (state == RE::MagicCaster::State::kNone && !caster->currentSpell) {
                    DrainSeen();
                    if (r.fired) {
                        return "fired";
                    }
                    return "the charge ended before Ready";
                }
                return in > r.spell->GetChargeTime() + kChargeSlack ? (r.fired ? "fired (hand still casting at the timeout)" : "never Ready") : nullptr;
            case Step::kFire:
                if (r.fired && state != RE::MagicCaster::State::kCasting) {  // (review) the spell leaves the hand first, then the piece comes back
                    return "fired";
                }
                return in > kFireSeconds ? (r.fired ? "fired (hand still casting at the timeout)" : "no cast event after the release") : nullptr;
            }
            return "?";
        }

        void Tick(double a_dt)
        {
            g_now += a_dt;
            std::scoped_lock l(g_lock);
            DrainSeen();
            for (auto it = g_runs.begin(); it != g_runs.end();) {
                auto  ptr = it->actor.get();
                auto* a = ptr.get();
                if (const char* over = Advance(a, *it)) {
                    Finish(a, *it, over);
                    SetBusy(it->actorId, false);
                    it = g_runs.erase(it);
                    --g_count;
                } else {
                    ++it;
                }
            }
        }

        // paces from its own thread: one task per step, never a task that queues itself again (the SKSE queue drains
        // until empty: that would run every step in one frame). Paused game: no step, the clock waits
        void Pace()
        {
            using Clock = std::chrono::steady_clock;
            auto last = Clock::now();
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(kTickMs));
                const auto now = Clock::now();
                double     dt = std::chrono::duration<double>(now - last).count();
                last = now;
                if (g_count.load() <= 0 || g_pending.exchange(true)) {
                    continue;
                }
                dt = (std::min)(dt, 0.25);
                SKSE::GetTaskInterface()->AddTask([dt] {
                    if (auto* ui = RE::UI::GetSingleton(); !ui || !ui->GameIsPaused()) {
                        Tick(dt);
                    }
                    g_pending.store(false);
                });
            }
        }

        using ScoreFn = float (*)(RE::CombatInventoryItem*, RE::CombatController*);
        constexpr std::size_t kHoldTables = 22;
        std::array<ScoreFn, kHoldTables> g_holdScore{};

        bool HeldBy(RE::CombatController* a_controller)
        {
            if (!a_controller || g_count.load() <= 0) {
                return false;
            }
            auto ptr = a_controller->attackerHandle.get();
            return ptr && Busy(ptr.get());
        }

        template <std::size_t I>
        struct HoldHook
        {
            static float Score(RE::CombatInventoryItem* a_entry, RE::CombatController* a_controller)
            {
                const float engine = g_holdScore[I](a_entry, a_controller);
                return HeldBy(a_controller) ? 0.0F : engine;
            }
            static void Install(REL::VariantID a_table)
            {
                REL::Relocation<std::uintptr_t> vtbl{ a_table };
                g_holdScore[I] = reinterpret_cast<ScoreFn>(vtbl.write_vfunc(0x0C, Score));
            }
        };
    }

    void InstallHold()
    {
        using namespace RE;
        HoldHook<0>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterArmor_[0]);
        HoldHook<1>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterBoundItem_[0]);
        HoldHook<2>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterCloak_[0]);
        HoldHook<3>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterDisarm_[0]);
        HoldHook<4>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterInvisibility_[0]);
        HoldHook<5>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterLight_[0]);
        HoldHook<6>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterOffensive_[0]);
        HoldHook<7>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterParalyze_[0]);
        HoldHook<8>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterReanimate_[0]);
        HoldHook<9>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterRestore_[0]);
        HoldHook<10>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterScript_[0]);
        HoldHook<11>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterStagger_[0]);
        HoldHook<12>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterSummon_[0]);
        HoldHook<13>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterTargetEffect_[0]);
        HoldHook<14>::Install(VTABLE_CombatInventoryItemMagicT_CombatInventoryItemMagic_CombatMagicCasterWard_[0]);
        HoldHook<15>::Install(VTABLE_CombatInventoryItemMelee[0]);
        HoldHook<16>::Install(VTABLE_CombatInventoryItemRanged[0]);
        HoldHook<17>::Install(VTABLE_CombatInventoryItemShield[0]);
        HoldHook<18>::Install(VTABLE_CombatInventoryItemOneHandedBlock[0]);
        HoldHook<19>::Install(VTABLE_CombatInventoryItemTorch[0]);
        HoldHook<20>::Install(VTABLE_CombatInventoryItemStaff[0]);
        HoldHook<21>::Install(VTABLE_CombatInventoryItemScroll[0]);
        spdlog::info("realcast: hold hooks installed ({} entry classes)", kHoldTables);
    }

    bool Start(RE::Actor* a_actor, RE::SpellItem* a_spell, RE::Actor* a_target)
    {
        if (!a_actor || !a_spell || !a_actor->Is3DLoaded() || a_actor->IsDead() || !g_threadOn.load()) {
            return false;
        }
        // (test 17/12) on the ground (bleeding out, knocked down, ragdoll) the hand never reaches Ready: the script's glow instead
        if (a_actor->IsBleedingOut() || a_actor->IsInRagdollState() ||
            a_actor->AsActorState()->GetKnockState() != RE::KNOCK_STATE_ENUM::kNormal) {
            spdlog::info("realcast: {} on the ground: no cast shown", a_actor->GetDisplayFullName());
            return false;
        }
        // the FAI's own real cast (its lend window, or an area spell the follower knows) is invisible to the hand check:
        // ask its DLL, when it is loaded and exports the check
        using BusyFn = bool (*)(std::uint32_t);
        static const BusyFn faiBusy = [] {
            auto* m = ::GetModuleHandleW(L"FollowerAutoInstinct.dll");
            return m ? reinterpret_cast<BusyFn>(::GetProcAddress(m, "FAI_RealCastBusy")) : nullptr;
        }();
        if (faiBusy && faiBusy(a_actor->GetFormID())) {
            spdlog::info("realcast: {} is in the FAI's cast: no cast shown", a_actor->GetDisplayFullName());
            return false;
        }
        const bool left = WornShield(a_actor) == nullptr;  // a shield in the left hand stays: the right casts
        auto*      caster = Caster(a_actor, left);
        if (!Idle(caster)) {
            spdlog::info("realcast: {} {} hand busy (caster state {}): no cast shown", a_actor->GetDisplayFullName(),
                left ? "left" : "right", caster ? static_cast<int>(caster->state.get()) : -1);
            return false;  // that hand is casting now (the AI, or another mod's cast): no show this time
        }
        // (review) a spell in that hand the actor does not know is lent by another mod (the FAI's real cast waiting to begin):
        // no show now, or our run would hand that spell back and leave it stuck
        if (auto* held = a_actor->GetEquippedObject(left); held) {
            if (auto* sp = held->As<RE::SpellItem>(); sp && sp != a_spell && !a_actor->HasSpell(sp)) {
                spdlog::info("realcast: {} holds {} lent by another mod: no cast shown", a_actor->GetDisplayFullName(), sp->GetName());
                return false;
            }
        }
        std::scoped_lock l(g_lock);
        for (auto& r : g_runs) {
            if (r.actorId == a_actor->GetFormID()) {
                return false;
            }
        }
        Run r;
        r.actor = a_actor->GetHandle();
        r.actorId = a_actor->GetFormID();
        r.spell = a_spell;
        r.left = left;
        r.target = a_target && a_target != a_actor ? a_target->GetHandle() : RE::ObjectRefHandle();
        r.start = g_now;
        r.stepAt = g_now;
        g_runs.push_back(std::move(r));
        SetBusy(a_actor->GetFormID(), true);
        ++g_count;
        return true;
    }

    bool Busy(const RE::Actor* a_actor)
    {
        if (!a_actor || g_count.load() <= 0) {
            return false;
        }
        std::scoped_lock l(g_busyLock);
        return std::find(g_busy.begin(), g_busy.end(), a_actor->GetFormID()) != g_busy.end();
    }

    bool BusyId(std::uint32_t a_id)
    {
        if (a_id == 0 || g_count.load() <= 0) {
            return false;
        }
        std::scoped_lock l(g_busyLock);
        return std::find(g_busy.begin(), g_busy.end(), a_id) != g_busy.end();
    }

    void OnCastEvent(RE::Actor* a_actor, RE::FormID a_spell)
    {
        if (!a_actor || g_count.load() <= 0) {
            return;
        }
        if (!Busy(a_actor)) {
            return;
        }
        std::scoped_lock c(g_castLock);
        if (g_castsSeen.size() < 64) {
            g_castsSeen.emplace_back(a_actor->GetFormID(), a_spell);
        }
    }

    void StartThread()
    {
        if (!g_threadOn.exchange(true)) {
            std::thread(Pace).detach();
        }
    }

    void EndAll(const char* a_why)
    {
        std::scoped_lock l(g_lock);
        g_applyNow = true;  // the save: the hands given back at once, before it is written
        for (auto& r : g_runs) {
            auto ptr = r.actor.get();
            Finish(ptr.get(), r, a_why);
        }
        g_runs.clear();
        g_applyNow = false;
        g_count.store(0);
        std::scoped_lock b(g_busyLock);
        g_busy.clear();
    }

    void Reset()
    {
        std::scoped_lock l(g_lock);
        g_runs.clear();
        g_count.store(0);
        std::scoped_lock b(g_busyLock);
        g_busy.clear();
    }
}

// for the FAI (or any mod): true while FAE's shown cast holds this actor's hand. Thread-safe
extern "C" __declspec(dllexport) bool FAE_RealCastBusy(std::uint32_t a_formID)
{
    return fae::realcast::BusyId(a_formID);
}
