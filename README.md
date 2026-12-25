# skill-editor

Qt6 graphical editor for LEGO Universe skill behavior trees.

> **Note:** This project was developed with significant AI assistance (Claude by Anthropic). All code has been reviewed and validated by the project maintainer, but AI-generated code may contain subtle issues. Contributions and reviews are welcome.

Part of the [LU-Rebuilt](https://github.com/LU-Rebuilt) project.

![The behavior tree of the Pocket Cannon in the skill editor](docs/images/skill-editor.png)

## Usage

```
skill_editor [cdclient.sqlite]
```

**Features:**
- Load CDClient SQLite databases
- Skill list with search and goto-behavior
- Zoomable graph visualization of behavior trees
- Node property editor with parameter definitions from behavior_schema.json
- Full undo/redo support
- Clone skills and subtrees
- Save/load behavior templates as JSON
- Locale file loading for localized skill names

## Editing Shared Behaviors

Edits are saved to the database right away. Many behaviors are used by more than one skill, directly or through a behavior above them. When you edit one of those, the open skill gets its own copy of the shared part and the edit goes to the copy, so the other skills stay as they are. A behavior that is not part of the open skill can only be edited if nothing else uses it.

Cloning and copying follow the schema: only parameters that name a behavior are pointed at the copies. All other numbers stay as they are, even if a behavior has the same ID.

Italic parameters are in the database but not in the schema for that behavior type. The game most likely ignores them.

## Tests

```
cmake -S . -B build -DSKILL_EDITOR_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build
build/skill_editor_tests cdclient.sqlite   # also checks every skill of a real database, on a copy
```

## Behavior Schema

The editor uses `behavior_schema.json` to define parameter names, types, and dynamic parameter patterns for each behavior template. This drives the node property editor — without a schema, behaviors are shown with raw database fields only.

**Loading order:**
1. `behavior_schema.json` next to the `skill_editor` executable
2. `behavior_schema.json` in the current working directory
3. `behavior_schema.json` in the source directory (development)
4. **Built-in fallback** — a copy of the schema is embedded in the executable at compile time. If no external file is found, the built-in version is used and a warning dialog is shown.

To customize the schema, place your own `behavior_schema.json` next to the executable. The file format is:

```json
{
  "behaviors": {
    "BehaviorName": {
      "template_id": 1,
      "params": [
        {"name": "param_name", "type": "float"},
        {"name": "ref_param", "type": "behavior", "back_ref": true},
        {"prefix": "dynamic_", "type": "float"},
        {"group": [{"prefix": "x_", "type": "float"}, {"prefix": "y_", "type": "float"}]}
      ]
    }
  }
}
```

**Parameter types:** `float`, `int`, `behavior` (reference to another behavior), `string`

**Special fields:**
- `default` — what the 1.10.64 client uses when the parameter is missing; shown in gray, as in "— (45)". It can also name another parameter whose value is used
- `required: true` — the client logs a message when the parameter is missing; `required: "check_range"` — only when that parameter is on
- `back_ref: true` — the parameter names a behavior elsewhere in the skill, such as the Start an End belongs to (shown as a dashed line in the graph)
- `prefix` — dynamic parameter: matches any column starting with this prefix
- `group` — paired dynamic parameters that repeat together
- Parameters tagged with `[B]` in the schema were confirmed from binary RE and should not be removed

## Building

```bash
cmake -B build
cmake --build build -j$(nproc)
```

For local development:

```bash
cmake -B build -DFETCHCONTENT_SOURCE_DIR_TOOL_COMMON=/path/to/local/tool-common
```

## Acknowledgments

- **[DarkflameServer](https://github.com/DarkflameServer/DarkflameServer)** — Behavior tree structure and CDClient database schema reference
- **Ghidra reverse engineering** of the original LEGO Universe client binary — behavior parameter identification

Third-party libraries:
- **[nlohmann/json](https://github.com/nlohmann/json)** v3.11.3 — JSON parsing (MIT license)

## License and credit

Copyright (C) 2026 [the LU-Rebuilt contributors](https://github.com/LU-Rebuilt). Free software under the [GNU Affero General Public License, version 3](LICENSE): use it, change it and pass it on, but keep the copyright line and the license, say what you changed, and offer the source code, also to people who only use it over a network. What you make with it is yours; the license is about the program, not about your mods.

You do not have to name us anywhere else. If you would like to:

> Made with [LU Skill Editor](https://github.com/LU-Rebuilt/skill-editor) by the LU-Rebuilt contributors

The libraries in it have licenses of their own: [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES).

LEGO and LEGO Universe are trademarks of the LEGO Group. This project is not affiliated with or endorsed by the LEGO Group, NetDevil or Gazillion Entertainment. The game's own files are not covered by this license.
