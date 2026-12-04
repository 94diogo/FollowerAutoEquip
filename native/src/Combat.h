#pragma once

namespace fae::combat
{
	// the combat AI's spell check (vtable hooks): at plugin load
	void Install();
	// the combat and equip events for the helmet: once the game's data is loaded
	void RegisterSinks();
	// another save about to load, or a new game: the DLL's combat state cleared
	void Reset();
	// (item 11) a member FAE looks after (asked about by the tick): the trade click is FAE's only for them
	bool IsMember(RE::FormID a_id);
	// (item 11) the stowed helmet forgotten when the player took that piece off in the trade window
	void ForgetStowed(RE::FormID a_actorID, RE::FormID a_pieceID);
	// FAE_Native's combat functions (spells by role, helmet only in combat)
	bool Register(RE::BSScript::IVirtualMachine* a_vm);
}
