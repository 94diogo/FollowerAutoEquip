# Follower Auto Equip — SKSE plugin source

Source code of `FollowerAutoEquip.dll`, the optional SKSE plugin of **Follower Auto Equip** (FAE), a Skyrim Special Edition mod: after a fight, followers take the upgrades off the bodies, by role, and the group brews, cooks, smiths and shops together.

The mod itself (installer, plugin, scripts, MCM) is on [Nexus Mods](https://www.nexusmods.com/skyrimspecialedition/mods/200247). This repository holds only the DLL source, published under the GPL as its license requires.

## What is here

```text
native/
├── src/                      the plugin (C++23, CommonLibSSE-NG)
│   ├── main.cpp              SKSE entry points, messaging
│   ├── Reads.cpp/.h          recipes, ingredients and spell tomes read at load
│   ├── Combat.cpp/.h         spells by role, heals, summons, fight end
│   ├── Loot.cpp/.h           body checks, ash piles, dropped weapons
│   └── Trade.cpp/.h          the trade window gift click and hint
├── FAE_Native.psc            Papyrus side of the native functions
├── CMakeLists.txt, CMakePresets.json, vcpkg.json, build.ps1
└── licenses (GPL-3.0, third-party notices, CommonLibSSE-NG exceptions)
extern/CommonLibSSE-NG        submodule, alandtse fork, tag v16.12.0
```

## Build

Requirements: Visual Studio 2022 Build Tools (C++ workload), CMake 3.21+, Ninja and vcpkg with `VCPKG_ROOT` set.

```powershell
git clone --recurse-submodules https://github.com/94diogo/FollowerAutoEquip
cd FollowerAutoEquip\native
.\build.ps1
```

The DLL lands in `native\build\release\FollowerAutoEquip.dll`. One build covers SE and AE (Address Library); tested on 1.6.1170. Not built for VR.

The DLL does nothing without `FollowerAutoEquip.esp` and the scripts from the Nexus download.

## License

GPL-3.0-or-later (`LICENSE`), because the plugin links CommonLibSSE-NG. Third-party notices are in `native/FollowerAutoEquip-THIRD-PARTY.txt`.

Author: SirTanejo.
