# CommonLibSSE-NG: traps to avoid (idea 29, read from Follower Tactics 12/12/2026)

Read in another project's code and its notes, not tested here. The FAE DLL falls into none of them today; keep it that way.

- `GetTargetActor` and `GetTargetAsActor` crash. Read the target from `CombatController::targetHandle`.
- `CombatEquipment` has its fields named wrong in the headers. Don't read it by field name.
- `"name"_gs` keeps the value in a static: read once, never again. Use `GameSettingCollection::GetSetting` each time.
- `EquipObject` with the "prevent removal" flag stays in the save. Don't set it.
- `UpdateArmorAbility` right after an equip applies the enchantment twice. Let the game do it.

## Seen in FAE itself

- `CombatInventoryItem::itemSlot.equipSlot` is the hand an entry would go in (0x13F42 right, 0x13F43 left, 0x13F45 both). The 2.19 hand rules read it; confirm in game with the "hands:" log lines.
