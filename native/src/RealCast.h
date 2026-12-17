#pragma once

namespace fae::realcast
{
    // (2.19, the author 17/12: "as magias e ações devem ter animações sempre") a scripted heal shows as a real cast:
    // FAE's show spell (no cost, no skill, an empty heal) lent to one hand, the hand's caster asked to begin, released at
    // Ready, then the hand given back. The animation, the sound, the projectile and the hit glow are the engine's; the
    // health itself is still restored by the script. The hand: the right one when the left holds a shield (the Paladin
    // keeps it), else the left. False when it cannot start (a run already in flight for this actor, the hand busy,
    // not loaded).
    bool Start(RE::Actor* a_actor, RE::SpellItem* a_spell, RE::Actor* a_target);

    bool Busy(const RE::Actor* a_actor);
    bool BusyId(std::uint32_t a_id);

    // the combat AI's score of every item, held at 0 for an actor whose run is in flight: the AI must not take the
    // hand back mid-cast
    void InstallHold();

    // the cast event sink: a spell left a hand of this actor
    void OnCastEvent(RE::Actor* a_actor, RE::FormID a_spell);

    // the pacing thread (started once the data is loaded)
    void StartThread();

    // save: every run ended now and the hands given back; load: forget them
    void EndAll(const char* a_why);
    void Reset();
}
