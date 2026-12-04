#pragma once

namespace fae::reads
{
	// Registers the FAE_Native script's functions (Papyrus side: src/scripts/FAE_Native.psc)
	bool Register(RE::BSScript::IVirtualMachine* a_vm);
}
