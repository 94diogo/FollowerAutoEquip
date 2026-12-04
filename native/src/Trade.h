#pragma once

namespace fae::trade
{
	// the trade window and the gift key: once the game's data is loaded
	void RegisterSinks();
	// FAE_Native's trade functions (the gift keys)
	bool Register(RE::BSScript::IVirtualMachine* a_vm);
}
