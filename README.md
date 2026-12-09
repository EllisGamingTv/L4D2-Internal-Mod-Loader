# Internal Mod Loader (IML)

**Beyond VPKs. Powered by Lua. Built for the community.**

Internal Mod Loader is a Lua-powered modding framework for Left 4 Dead 2, designed to go beyond the limitations of traditional VPK addons and unlock new customization possibilities.

Unlike conventional addons, IML operates internally within the game, allowing scripts to extend runtime behavior rather than simply replace existing assets. This opens the door to features such as No Visual Recoil, advanced viewmodel customization, and expanded addon support in Versus environments.

### Key Features

- **Beyond VPKs** — Enable advanced modifications that traditional VPK addons cannot achieve.
- **Embedded Lua Engine** — Develop custom mods using Lua without requiring C++ knowledge.
- **Dynamic Script Management** — Load, unload, and reload scripts while the game is running, without restarting.
- **Standalone Interface** — Manage scripts through a dedicated external ImGui window while the core loader operates internally.
- **Transparent Scripting** — Only the core loader is compiled. Every Lua script remains human-readable, editable, and inspectable.
- **Extensible Lua API** — Provide developers with a documented API to create their own modifications.
- **Community-Driven** — Allow anyone to create, customize, and share scripts.
- **Modular Architecture** — Extend the framework without modifying or recompiling the loader.
- **Script Console** — Monitor script activity, errors, and debug messages in real time.

### Potential Use Cases

- No Visual Recoil.
- Advanced viewmodel customization.
- Expanded VPK addon support in Versus sessions.
- Custom HUD elements.
- Advanced visual customization.
- Community-created Lua extensions.

### Project Vision

IML aims to become an extensible modding platform rather than a collection of predefined modifications. By combining an internal C++ core, an embedded Lua engine, and a standalone management interface, it provides the foundation for a new generation of Left 4 Dead 2 mods.

**One loader. Endless community creations.**
