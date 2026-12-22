#pragma once
// db_source.h — Load skill/behavior data from CDClient SQLite or FDB.
//
// Supports two data sources:
//   1. SQLite (.sqlite) — DarkflameServer's CDServer.sqlite or community CDClient
//   2. FDB (.fdb) — Original client CDClient.fdb (via lu_assets FDB parser)
//
// Both are read into the same in-memory model: skills, behaviors, parameters, template names.

#include <cstdint>
#include <unordered_set>
#include <variant>
#include <string>
#include <unordered_map>
#include <vector>

namespace skill_editor {

// A behavior template type (e.g. "BasicAttack", "And", "AoE")
struct BehaviorTemplateName {
    int template_id = 0;
    std::string name;
};

// A database value, and a whole table row with every column the database has. Rows that
// are deleted or copied go through these, so columns the editor does not show survive.
using SqlValue = std::variant<std::monostate, int64_t, double, std::string>;
struct SqlRow {
    std::vector<std::string> columns;
    std::vector<SqlValue> values;
};

// How a parameter's value refers to another behavior.
enum class ParamRef {
    None,   // a plain number
    Child,  // cast as part of this behavior
    Back,   // names a behavior elsewhere in the skill (End's start_action,
            // AlterChainDelay's chain_action)
};

// A behavior node in the tree
struct BehaviorTemplate {
    int behavior_id = 0;
    int template_id = 0;     // → BehaviorTemplateName
    int effect_id = 0;
    std::string effect_handle;
    bool null_handle = false;  // effectHandle is NULL in the database, not ""
};

// A parameter on a behavior node
struct BehaviorParameter {
    int behavior_id = 0;
    std::string parameter_id; // e.g. "on_success", "max damage", "radius"
    double value = 0.0;
};

// A skill entry (root of a behavior tree)
struct SkillBehavior {
    int skill_id = 0;
    int behavior_id = 0;      // Root behavior node
    int imagination_cost = 0;
    double cooldown = 0.0;
    int cooldown_group = 0;
    int skill_icon = 0;
    std::string gate_version;
};

// Object-skill assignment
struct ObjectSkill {
    int object_template = 0; // LOT
    int skill_id = 0;
    int cast_on_type = 0;
};

// All loaded data
struct CdClientData {
    std::unordered_map<int, BehaviorTemplateName> template_names;  // templateID → name
    std::unordered_map<int, BehaviorTemplate> behaviors;           // behaviorID → template
    std::unordered_map<int, std::vector<BehaviorParameter>> params; // behaviorID → params
    std::vector<SkillBehavior> skills;
    std::unordered_map<int, std::string> skill_names;              // skillID → display name from locale.xml
    std::unordered_map<int, std::vector<ObjectSkill>> skill_objects; // skillID → objects that use it
    std::unordered_map<int, std::vector<ObjectSkill>> object_skills; // LOT → skills assigned to it
    std::unordered_map<int, std::string> object_names;             // LOT → display name from Objects table

    // Helpers
    std::string behavior_type_name(int behavior_id) const;
    std::vector<std::pair<std::string, int>> child_behaviors(int behavior_id) const;

    // How many skills reference this behavior (directly as root)?
    int skill_ref_count(int behavior_id) const;
    // How many other behaviors reference this one (via parameters)?
    int behavior_ref_count(int behavior_id) const;

    // What this parameter refers to, going by the behavior's type and the schema.
    ParamRef ref_kind(const BehaviorParameter& p) const;
    // The skill's root and everything it casts.
    std::unordered_set<int> skill_tree(int skill_id) const;
};

// Load from SQLite file
CdClientData load_from_sqlite(const std::string& path);

// Load from FDB file (uses lu_assets parser)
CdClientData load_from_fdb(const std::string& path);

// Auto-detect format and load
CdClientData load_cdclient(const std::string& path);

// What a parameter of this behavior type refers to. The same name can be a behavior in one
// type and unused in another, so this always goes by type.
ParamRef param_ref(int template_id, const std::string& param_name);

// Schema type of a parameter ("int", "float", "bool", "behavior"); empty if not listed.
std::string param_type(int template_id, const std::string& param_name);

struct ParamDef {
    std::string name;
    std::string type;   // "int", "float", "bool", "behavior"
    std::string unset;  // what the 1.10.64 client uses when it is missing: a number,
                        // another parameter's name, "required", "required with X" (when X
                        // is on), or empty if not known
};

// A single member of a dynamic parameter group.
struct DynamicParamMember {
    std::string prefix;  // e.g. "behavior ", "include_faction"
    std::string type;    // "int", "float", "bool", "behavior"
};

// A group of repeatable parameters that share the same numbering.
// e.g. SwitchMultiple has "behavior N" + "value N" as a paired group.
// Single (unpaired) dynamic params are a group of one.
struct DynamicParamDef {
    std::vector<DynamicParamMember> members;
};

// Get the known parameter schema for a behavior template name.
// Returns empty vector if unknown.
const std::vector<ParamDef>& get_behavior_param_schema(const std::string& template_name);

// Get the dynamic (repeatable) parameter definitions for a behavior template.
// Returns empty vector if the behavior has no dynamic params.
const std::vector<DynamicParamDef>& get_behavior_dynamic_params(const std::string& template_name);

// Load skill names from locale.xml (SkillBehavior_<id>_name entries).
// Returns map of skillID → en_US display name.
std::unordered_map<int, std::string> load_locale_skill_names(const std::string& locale_xml_path);

// Write a parameter value back to the database.
void save_parameter(CdClientData& data, const std::string& db_path,
                    int behavior_id, const std::string& parameter_id, double value);

// Update effect_id and effect_handle on a behavior node (BehaviorTemplate table).
void save_effect(CdClientData& data, const std::string& db_path,
                 int behavior_id, int effect_id, const std::string& effect_handle);

// Create a new empty behavior with the given template type. Returns new behaviorID.
int create_behavior(CdClientData& data, const std::string& db_path, int template_id);

// Create a new skill pointing to an existing behavior. Returns new skillID.
int create_skill(CdClientData& data, const std::string& db_path, int root_behavior_id,
                 int imagination_cost = 0, double cooldown = 0.0);

// Copy behaviors and everything they cast, with new IDs. References between copied
// behaviors point at the copies; every other value stays as it is. Returns old ID -> new ID.
std::unordered_map<int, int> clone_behaviors(CdClientData& data, const std::string& db_path,
                                             const std::vector<int>& roots);

// Clone one behavior and everything it casts. Returns the new root behaviorID.
int clone_subtree(CdClientData& data, const std::string& db_path, int source_behavior_id);

// Clone an entire skill (clones the root behavior subtree + creates new skill entry).
// Returns new skillID.
int clone_skill(CdClientData& data, const std::string& db_path, int source_skill_id);

// Delete behaviors with their parameters, and put them back. Each is one saved step.
void delete_behaviors(CdClientData& data, const std::string& db_path, const std::vector<int>& ids);
void insert_behaviors(CdClientData& data, const std::string& db_path,
                      const std::vector<BehaviorTemplate>& behaviors,
                      const std::unordered_map<int, std::vector<BehaviorParameter>>& params);

// Delete a behavior and all its parameters from the database.
void delete_behavior(CdClientData& data, const std::string& db_path, int behavior_id);

// What has to be copied before a behavior can be edited without changing other skills.
struct EditPlan {
    bool in_skill = false;      // the behavior is part of the skill
    bool used_elsewhere = false;
    std::vector<int> clone;     // topmost shared behaviors above it (or itself)
};
EditPlan plan_edit(const CdClientData& data, int skill_id, int behavior_id);

// Point a skill at another root behavior.
void set_skill_root(CdClientData& data, const std::string& db_path, int skill_id, int behavior_id);

// Delete a skill from the database. Returns its complete row(s) for insert_skill_rows.
std::vector<SqlRow> delete_skill(CdClientData& data, const std::string& db_path, int skill_id);

// --- Raw insert/delete helpers for undo/redo (insert with specific IDs) ---

// Insert a behavior with all fields specified (for redo re-insertion).
void insert_behavior_raw(CdClientData& data, const std::string& db_path,
                         const BehaviorTemplate& bt);

// Insert a single parameter (for redo re-insertion).
void insert_parameter_raw(CdClientData& data, const std::string& db_path,
                          const BehaviorParameter& bp);

// Put back a skill that delete_skill removed.
void insert_skill_rows(CdClientData& data, const std::string& db_path,
                       const SkillBehavior& sb, const std::vector<SqlRow>& rows);

// Delete a single parameter from a behavior (not all params).
void delete_parameter(CdClientData& data, const std::string& db_path,
                      int behavior_id, const std::string& parameter_id);

// Insert an object-skill assignment into the database and in-memory data.
void insert_object_skill(CdClientData& data, const std::string& db_path,
                         const ObjectSkill& os);

// Delete an object-skill assignment from the database and in-memory data. Returns its
// complete row(s) for insert_object_skill_rows.
std::vector<SqlRow> delete_object_skill(CdClientData& data, const std::string& db_path,
                         int object_template, int skill_id);

// Put back an assignment that delete_object_skill removed.
void insert_object_skill_rows(CdClientData& data, const std::string& db_path,
                              const ObjectSkill& os, const std::vector<SqlRow>& rows);

// Update the castOnType for an object-skill assignment.
void update_object_skill_cast_type(CdClientData& data, const std::string& db_path,
                                   int object_template, int skill_id, int new_cast_on_type);

// Save a subtree as a named JSON template file.
void save_template(const CdClientData& data, int root_behavior_id,
                   const std::string& template_path);

// Load a template and insert it into the database. Returns new root behaviorID.
int load_template(CdClientData& data, const std::string& db_path,
                  const std::string& template_path);

} // namespace skill_editor
