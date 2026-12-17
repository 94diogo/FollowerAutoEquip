Scriptname FAE_Native Hidden
{(2.14) The optional SKSE plugin's functions (SKSE/Plugins/FollowerAutoEquip.dll, source in native/): the reads of the
 whole load order at load (recipes, ingredients, spell tomes, the load order's signature) done in C++. Every caller asks
 Ready() first and falls back to its Papyrus loop without the DLL (VR, an unsupported game version, left out).}

; the functions' version this script was written for: the DLL's ApiVersion() must be the same (an old script with a new
; DLL, or the other way round, is never mixed)
Int Function ExpectedApi() Global
	Return 22
EndFunction

; the DLL is loaded and speaks this script's version. SKSE answers -1 for a plugin that isn't loaded, so the native
; below is only called with the DLL there
Bool Function Ready() Global
	If SKSE.GetPluginVersion("FollowerAutoEquip") == -1
		Return False
	EndIf
	Return ApiVersion() == ExpectedApi()
EndFunction

Int Function ApiVersion() Global Native

; (2.14, stage 3) spells by role: the schools the combat AI may pick for this follower (1 Alteration, 2 Conjuration,
; 4 Destruction, 8 Illusion, 16 Restoration, 32 Alteration armor only; 2.17.1: 2048 attack spells only above half the
; magicka, 4096 only at or below half; 0: no spell at all; -1: no filter). Powers,
; shouts, scrolls, staffs and FAE's own spells are never held back. Kept by the DLL until the next load
Function SetRoleSpells(Actor akActor, Int aiMask) Global Native
Function ClearRoleSpells() Global Native
; (2.14, stage 3, item 6) an Archer with ammo for their bow (1) never has a melee weapon picked by the combat AI; with none
; (0) the AI draws the kit's sword on its own. -1: not an Archer. Mask bit 64 (RoleSpellMask, the Healer): the stronger a
; heal the Healer knows, the more the combat AI wants it (item 7)
Function SetArcherAmmo(Actor akActor, Int aiState) Global Native
; (2.14.3) a follower bleeding out back on their feet (health alone leaves an essential teammate down until the fight
; ends): True when they were down and are up now
Bool Function StandUp(Actor akActor) Global Native

; (2.14, stage 3) helmet only in combat: the mode on or off (off: the stowed helmets back on), the members watched
; (akStowed: the helmet the save says is in the bag), the stowed one (mod event FAE_HelmetChanged when it changes),
; and a clean start at each load (nothing put back on)
Function HelmetMode(Bool abOn) Global Native
Function HelmetWatch(Actor akActor, Bool abOn, Form akStowed) Global Native
Form Function HelmetOf(Actor akActor) Global Native
Function HelmetClear() Global Native
; how many times the DLL cleared its combat state (another save, a new game): FAE syncs again when it changed
Int Function ResetCount() Global Native
; (2.14, DLL item 9) True once after an armor piece or a weapon was put on akActor (by the game or by FAE). A teammate is
; watched from the start; anyone else from their first call
Bool Function TakeEquipChanged(Actor akActor) Global Native
; (2.14, DLL item 10) the game's combat groups of the player and the members: 1 a living enemy still known, 0 none, -1 no
; combat group to read
Int Function FoesKnown() Global Native
; (2.14, DLL item 8) the Item Equip Restrictor keyword ("RestrictEquip:...") that would stop akActor from wearing akPiece;
; "" when none would, or when Item Equip Restrictor is not installed (its keywords then do nothing)
String Function EquipRestricted(Actor akActor, Form akPiece) Global Native
; (review 2.14) cheap: Item Equip Restrictor is installed and akPiece has a "RestrictEquip:" keyword (EquipRestricted only then)
Bool Function HasEquipRestriction(Form akPiece) Global Native
; (2.14, DLL item 3) the ash pile akBody became (a disintegration): None when it didn't
ObjectReference Function AshPileOf(Actor akBody) Global Native
; (after 2.14.5, API 13) the soul (1 petty ... 5 grand; 0: none) of the filled gem picked from akOwner's bag, each gem read
; with its own soul (a gem the player filled is the empty gem's form with the soul on it: SoulGem.GetSoulSize reads 0
; there). The smallest giving afNeed of charge, else the biggest (afNeed 0: the smallest). abTake removes that very gem.
; Never Azura's Star, the Black Star, a quest's gem, nor (abNoFavorites) one the player favorited
Int Function TakeSoul(ObjectReference akOwner, Float afNeed, Bool abTake, Bool abNoFavorites) Global Native
; how many filled gems akOwner carries, read the same way
Int Function FilledGemCount(ObjectReference akOwner) Global Native
; (after 2.14.5, API 14) the charge of the weapon akActor wears in aiHand (1 right, 0 left) set to afCharge: on the actor
; value (what casts and hits spend while it is worn) and on the item (what it keeps once taken off, what
; WornObject.GetItemCharge reads). False: no worn weapon in that hand
Bool Function SetWornCharge(Actor akActor, Int aiHand, Float afCharge) Global Native
; (2.16) a weapon akActor carries but does not wear (a staff the game put away once empty): how much charge its emptiest
; copy lacks (0: none carried, or all full), and afEnergy added to that copy, up to its most (False: no copy to fill)
Float Function CarriedChargeRoom(Actor akActor, Form akItem) Global Native
Bool Function AddCarriedCharge(Actor akActor, Form akItem, Float afEnergy, Int aiHand) Global Native
; (2.14, DLL item 11) the gift keys the DLL follows for the trade window's click (keyboard scan code, SKSE gamepad code),
; and whether the click is on. With Follower Equip Control loaded the click stays off (ClickEquipOn False)
Function SetGiftKeys(Int aiKeyboard, Int aiGamepad, Bool abOn) Global Native
Bool Function ClickEquipOn() Global Native
; (2.14, DLL items 1 and 2) how much better akPiece could at most be than what it would replace on akActor: 0 or less means
; FAE_Controller.TryEquipArmor would surely find it not better. A huge number when the bound can't tell (weighed in full)
Float Function ArmorMargin(Actor akActor, Armor akPiece, Float afMaxWeight, Int aiClassMask, Bool abUniform, Armor akStowed) Global Native
; (2.14, DLL item 2) the armor pieces among akItems surely not better for any of akTakers (ArmorMargin for each, with the
; same index in the other arrays): their weighing is skipped for everyone
; (2.14, DLL item 2) one code per item of a body: +1 skip (a token, or in akListed), +2 surely not better for the player,
; +4 armor surely not better for any of akTakers (never jewelry)
Int[] Function CorpseItemCodes(Form[] akItems, Form[] akListed, Actor[] akTakers, Float[] afMaxWeights, Int[] aiClassMasks, Bool abUniform, Form[] akStowed, Int[] aiKindMasks, Int[] aiDuals) Global Native
; (2.14, DLL items 1 and 2) FAE_Controller.TryEquipWeapon would surely refuse akWeapon for akActor (in either hand)
Bool Function WeaponSurelyWorse(Actor akActor, Weapon akWeapon, Float afMaxWeight, Int aiKindMask, Bool abDual) Global Native
; (perf 2.14.7) the pieces among akItems that akOwner holds and that could be sold whatever bag they are in (worth
; something, playable, not a token; a weapon or armor neither enchanted nor rare; a misc object a clutter piece):
; FAE_Extra.Sellable's per-bag checks run only for these
Form[] Function SaleCandidates(Actor akOwner, Form[] akItems) Global Native
Form[] Function SurelyWorseForAll(Form[] akItems, Actor[] akTakers, Float[] afMaxWeights, Int[] aiClassMasks, Bool abUniform, Form[] akStowed) Global Native
; (2.14, DLL item 4) weapons dropped this session within afRadius of akBody, loaded, not owned by a faction, less than
; afHeight apart in height (FAE_Controller.DroppedToBody checks each one as before)
ObjectReference[] Function DroppedWeaponsNear(Actor akBody, Float afRadius, Float afHeight) Global Native

; (2.18, API 20) True when a healing circle (the FAI Healer's, Skyrim's CircleVitalityHazard) stands within 300 units of akActor
Bool Function InHealCircle(Actor akActor) Global Native

; (2.19, API 21) the spells akActor cast of one school since the last call (0 Destruction, 1 Restoration, 2 Conjuration,
; 3 Alteration, 4 Illusion); only members FAE told about (SetRoleSpells), never FAE's own spells. The count goes back to 0
Int Function TakeCasts(Actor akActor, Int aiSchool) Global Native

; (2.19, API 21) akActor's real hits of one kind since the last call: 0 one-handed, 1 two-handed, 2 bow or crossbow dealt
; (bound weapons too); 3 blocked, 4 taken; 5 sneak attacks. The count goes back to 0
Int Function TakeHits(Actor akActor, Int aiKind) Global Native

; (2.19, API 21) plays a sound of the game's interface by its descriptor's editor ID (UISpellLearned, UIActivateFail)
Function UiSound(String asEditorID) Global Native

; (2.19, API 22) a scripted heal shown as a real cast: FAE's show spell (no cost, no heal) lent to akHealer's hand (the right
; one when the left holds a shield) and cast at akPatient, the hand given back after. False: not this time (the hand
; busy, a show already in flight, not loaded). The health is still restored by the caller
Bool Function CastShow(Actor akHealer, Actor akPatient, Spell akShow) Global Native
; (2.19, API 22) a show of akActor still in flight
Bool Function CastShowBusy(Actor akActor) Global Native

; FAE_Controller.LoadOrderSig's rule, the same string
String Function LoadOrderSig() Global Native

; (2.15, the compatibility wildcard) the plugins other than the game and this mod that hold the follower now: quests with
; them in an alias, the AI package running, the default outfit. "plugin:alias|plugin:package|...", "" when none
String Function TugSource(Actor akFollower) Global Native

; (2.15) the MCM's list of mods: a plugin's name as its file spells it, without the extension ("" when not loaded)
String Function PluginTitle(String asPlugin) Global Native

; FAE_Controller.BuildTomeSpells: akKeep (the saved list, as it was), then each spell a spell tome teaches that isn't there
Form[] Function TomeSpells(Form[] akKeep) Global Native

; FAE_Extra.BuildCookbook's loop: reads every recipe once (the getters below hand the lists out). Returns the recipes read
Int Function ScanRecipes(Keyword akWheel, Keyword akTable, Keyword akForge, Keyword akSmelter, Keyword akTan) Global Native
Form[] Function TemperPieces() Global Native ; the tempered pieces, the first recipe of each
Form[] Function TemperMats() Global Native ; their material, in the same order
Form[] Function AmmoRecipes() Global Native ; the forge's ammo recipes (AmmoRecipeOk still applies)
Form[] Function ForgePieces() Global Native ; weapons and armor made at the forge, the first recipe of each
Form[] Function ForgeRecipes() Global Native ; their recipe, in the same order
Form[] Function SmeltOut() Global Native ; what the smelter makes, once each
Form[] Function TanRecipes() Global Native ; the rack's one-material recipes (MadeAtRack still applies)
Form[] Function DishRecipes() Global Native ; a potion or food made at any other station (the food and allowed checks still apply)

; (from the same read) the lists after FAE_Extra's own checks, made in C++: the ammo after AmmoRecipeOk, the rack's
; recipes after MadeAtRack, the dishes after IsFoodHere, the allowed list (akAllowed: FAE_CookAllow) and PlainIngredients
Form[] Function FinalAmmo() Global Native
Form[] Function FinalTan() Global Native
Form[] Function FinalDishes(Form[] akAllowed) Global Native

; FAE_Extra.TemperMaterial / ForgeQty: each piece's tempering material and forge recipe, asked of the DLL (the lists
; aren't written into the save piece by piece). The first ask of a game session reads the recipes if they weren't yet
Form Function TemperMatOf(Form akPiece) Global Native
Form Function ForgeRecipeOf(Form akPiece) Global Native

; (2.14) Ready(), asked once a load (FAE_Controller.OnGameLoaded writes it): for the lookups asked piece by piece
Bool Function Ok() Global
	Int v = StorageUtil.GetIntValue(None, "FAE_NativeOk", -1)
	If v < 0
		v = Ready() as Int
		StorageUtil.SetIntValue(None, "FAE_NativeOk", v)
	EndIf
	; (review 2.14) the value comes from the save: a script resumed or a load event before OnGameLoaded may read the
	; 1 of a game that had the DLL, in a game without it. One quick check keeps unbound functions from being called
	Return v == 1 && SKSE.GetPluginVersion("FollowerAutoEquip") != -1
EndFunction

; FAE_Party.BuildAlchemy: the playable ingredients with one of these effects, never akExclude, in the game's order
Form[] Function IngredientsWithEffects(MagicEffect[] akEffects, Form akExclude) Global Native

; (2.16) FAE_Controller.ForgetSpell: the spell stays out of the fights of this session (the combat list was made before)
Function ForgotSpell(Actor akActor, Spell akSpell) Global Native
; (2.16) taken off the forgotten list again (a tome taught it again)
Function RememberSpell(Actor akActor, Spell akSpell) Global Native
; (2.16) after an equip in a fight: the combat AI makes its list again. False when no fight's list was there
Bool Function RefreshCombatList(Actor akActor) Global Native
; (2.16) 1 the combat AI may cast it; 0 never (Soul Trap, Detect Life, Calm...); 2 a hostile spell on the caster (Fire Storm)
Int Function SpellAiUse(Spell akSpell) Global Native
; (2.16) the carry limit the game applies, its perk entries included (GetActorValue("CarryWeight") misses them)
Float Function CarryLimit(Actor akActor) Global Native
; (2.16) a boss by the game's records: a dungeon's Boss reference, a dragon, a dragon priest, a named boss
Bool Function IsBoss(Actor akActor) Global Native

; (2.16) the carry limit to weigh against: the game's own (perk entries included) with the DLL, CarryWeight without it
Float Function CarryCap(Actor akActor) Global
	If akActor && Ok()
		Float v = CarryLimit(akActor)
		If v > 0.0
			Return v
		EndIf
	EndIf
	Return akActor.GetActorValue("CarryWeight")
EndFunction

; (2.16) puts on akItem's best copy (enchanted first, then the most tempered) when the follower has a plain one too.
; False: nothing to choose, EquipItem as before
Bool Function EquipBestCopy(Actor akActor, Form akItem) Global Native
