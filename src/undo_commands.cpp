#include "undo_commands.h"

#include <unordered_set>

namespace skill_editor {

// Helper: snapshot a behavior and everything it casts, right after they were created.
static void snapshot_created(const CdClientData& data, int root_id,
                             std::vector<BehaviorTemplate>& out_behaviors,
                             std::unordered_map<int, std::vector<BehaviorParameter>>& out_params) {
    out_behaviors.clear();
    out_params.clear();
    std::vector<int> queue = {root_id};
    std::unordered_set<int> visited;
    while (!queue.empty()) {
        int bid = queue.back(); queue.pop_back();
        if (!visited.insert(bid).second) continue;
        auto bit = data.behaviors.find(bid);
        if (bit == data.behaviors.end()) continue;
        out_behaviors.push_back(bit->second);
        auto pit = data.params.find(bid);
        if (pit != data.params.end()) out_params[bid] = pit->second;
        for (const auto& [name, child] : data.child_behaviors(bid)) queue.push_back(child);
    }
}

// Helper: delete all behaviors in a snapshot from DB + in-memory.
static void delete_snapshot(CdClientData& data, const std::string& db_path,
                            const std::vector<BehaviorTemplate>& behaviors) {
    std::vector<int> ids;
    for (const auto& bt : behaviors) ids.push_back(bt.behavior_id);
    delete_behaviors(data, db_path, ids);
}

// ===========================================================================
// 1. SaveParameterCommand
// ===========================================================================

SaveParameterCommand::SaveParameterCommand(
    CdClientData& data, const std::string& db_path,
    int behavior_id, const std::string& param_id,
    double old_value, double new_value, bool was_insert,
    RefreshCallback refresh)
    : QUndoCommand(QString("Change %1 on behavior %2")
          .arg(QString::fromStdString(param_id)).arg(behavior_id))
    , data_(data), db_path_(db_path), behavior_id_(behavior_id)
    , param_id_(param_id), old_value_(old_value), new_value_(new_value)
    , was_insert_(was_insert), refresh_(refresh) {}

void SaveParameterCommand::redo() {
    if (first_redo_) { first_redo_ = false; return; } // Already applied by caller
    save_parameter(data_, db_path_, behavior_id_, param_id_, new_value_);
    if (refresh_) refresh_(behavior_id_);
}

void SaveParameterCommand::undo() {
    if (was_insert_) {
        delete_parameter(data_, db_path_, behavior_id_, param_id_);
    } else {
        save_parameter(data_, db_path_, behavior_id_, param_id_, old_value_);
    }
    if (refresh_) refresh_(behavior_id_);
}

bool SaveParameterCommand::mergeWith(const QUndoCommand* other) {
    auto* o = dynamic_cast<const SaveParameterCommand*>(other);
    if (!o) return false;
    if (o->behavior_id_ != behavior_id_ || o->param_id_ != param_id_) return false;
    new_value_ = o->new_value_;
    return true;
}

// ===========================================================================
// 2. SaveEffectCommand
// ===========================================================================

SaveEffectCommand::SaveEffectCommand(
    CdClientData& data, const std::string& db_path,
    int behavior_id,
    int old_effect_id, const std::string& old_effect_handle,
    int new_effect_id, const std::string& new_effect_handle,
    RefreshCallback refresh)
    : QUndoCommand(QString("Change effect on behavior %1").arg(behavior_id))
    , data_(data), db_path_(db_path), behavior_id_(behavior_id)
    , old_effect_id_(old_effect_id), new_effect_id_(new_effect_id)
    , old_effect_handle_(old_effect_handle), new_effect_handle_(new_effect_handle)
    , refresh_(refresh) {}

void SaveEffectCommand::redo() {
    if (first_redo_) { first_redo_ = false; return; }
    save_effect(data_, db_path_, behavior_id_, new_effect_id_, new_effect_handle_);
    if (refresh_) refresh_(behavior_id_);
}

void SaveEffectCommand::undo() {
    save_effect(data_, db_path_, behavior_id_, old_effect_id_, old_effect_handle_);
    if (refresh_) refresh_(behavior_id_);
}

// ===========================================================================
// 3. CreateBehaviorCommand
// ===========================================================================

CreateBehaviorCommand::CreateBehaviorCommand(
    CdClientData& data, const std::string& db_path,
    int template_id, RefreshCallback refresh)
    : QUndoCommand(QString("Create behavior (template %1)").arg(template_id))
    , data_(data), db_path_(db_path), template_id_(template_id)
    , refresh_(refresh) {}

void CreateBehaviorCommand::redo() {
    if (first_redo_) {
        first_redo_ = false;
        created_id_ = create_behavior(data_, db_path_, template_id_);
        snapshot_ = data_.behaviors[created_id_];
        return;
    }
    insert_behavior_raw(data_, db_path_, snapshot_);
    if (refresh_) refresh_(created_id_);
}

void CreateBehaviorCommand::undo() {
    delete_behavior(data_, db_path_, created_id_);
    if (refresh_) refresh_(0);
}

// ===========================================================================
// 4. CreateSkillCommand
// ===========================================================================

CreateSkillCommand::CreateSkillCommand(
    CdClientData& data, const std::string& db_path,
    int root_behavior_id, int imagination_cost, double cooldown,
    RefreshCallback refresh)
    : QUndoCommand(QString("Create skill"))
    , data_(data), db_path_(db_path), root_behavior_id_(root_behavior_id)
    , imagination_cost_(imagination_cost), cooldown_(cooldown)
    , refresh_(refresh) {}

void CreateSkillCommand::redo() {
    if (first_redo_) {
        first_redo_ = false;
        created_id_ = create_skill(data_, db_path_, root_behavior_id_,
                                   imagination_cost_, cooldown_);
        for (const auto& s : data_.skills)
            if (s.skill_id == created_id_) { snapshot_ = s; break; }
        return;
    }
    insert_skill_rows(data_, db_path_, snapshot_, rows_);
    if (refresh_) refresh_(0);
}

void CreateSkillCommand::undo() {
    rows_ = delete_skill(data_, db_path_, created_id_);
    if (refresh_) refresh_(0);
}

// ===========================================================================
// 5. DeleteBehaviorCommand
// ===========================================================================

DeleteBehaviorCommand::DeleteBehaviorCommand(
    CdClientData& data, const std::string& db_path,
    int behavior_id, RefreshCallback refresh)
    : QUndoCommand(QString("Delete behavior %1").arg(behavior_id))
    , data_(data), db_path_(db_path), behavior_id_(behavior_id)
    , refresh_(refresh) {}

void DeleteBehaviorCommand::redo() {
    if (first_redo_) {
        first_redo_ = false;
        // Snapshot before deleting
        auto bit = data_.behaviors.find(behavior_id_);
        if (bit != data_.behaviors.end()) bt_snapshot_ = bit->second;
        auto pit = data_.params.find(behavior_id_);
        if (pit != data_.params.end()) params_snapshot_ = pit->second;
    }
    delete_behavior(data_, db_path_, behavior_id_);
    if (refresh_) refresh_(0);
}

void DeleteBehaviorCommand::undo() {
    std::unordered_map<int, std::vector<BehaviorParameter>> params;
    if (!params_snapshot_.empty()) params[behavior_id_] = params_snapshot_;
    insert_behaviors(data_, db_path_, {bt_snapshot_}, params);
    if (refresh_) refresh_(behavior_id_);
}

// ===========================================================================
// 6. DeleteSkillCommand
// ===========================================================================

DeleteSkillCommand::DeleteSkillCommand(
    CdClientData& data, const std::string& db_path,
    int skill_id, RefreshCallback refresh)
    : QUndoCommand(QString("Delete skill %1").arg(skill_id))
    , data_(data), db_path_(db_path), skill_id_(skill_id)
    , refresh_(refresh) {}

void DeleteSkillCommand::redo() {
    if (first_redo_) {
        first_redo_ = false;
        for (const auto& s : data_.skills)
            if (s.skill_id == skill_id_) { snapshot_ = s; break; }
    }
    rows_ = delete_skill(data_, db_path_, skill_id_);
    if (refresh_) refresh_(0);
}

void DeleteSkillCommand::undo() {
    insert_skill_rows(data_, db_path_, snapshot_, rows_);
    if (refresh_) refresh_(0);
}

// ===========================================================================
// 7. CloneSubtreeCommand
// ===========================================================================

CloneSubtreeCommand::CloneSubtreeCommand(
    CdClientData& data, const std::string& db_path,
    int source_behavior_id, RefreshCallback refresh)
    : QUndoCommand(QString("Clone subtree from behavior %1").arg(source_behavior_id))
    , data_(data), db_path_(db_path), source_behavior_id_(source_behavior_id)
    , refresh_(refresh) {}

void CloneSubtreeCommand::redo() {
    if (first_redo_) {
        first_redo_ = false;
        cloned_root_id_ = clone_subtree(data_, db_path_, source_behavior_id_);
        snapshot_created(data_, cloned_root_id_, created_behaviors_, created_params_);
        return;
    }
    insert_behaviors(data_, db_path_, created_behaviors_, created_params_);
    if (refresh_) refresh_(cloned_root_id_);
}

void CloneSubtreeCommand::undo() {
    delete_snapshot(data_, db_path_, created_behaviors_);
    if (refresh_) refresh_(source_behavior_id_);
}

// ===========================================================================
// 8. CloneSkillCommand
// ===========================================================================

CloneSkillCommand::CloneSkillCommand(
    CdClientData& data, const std::string& db_path,
    int source_skill_id, RefreshCallback refresh)
    : QUndoCommand(QString("Clone skill %1").arg(source_skill_id))
    , data_(data), db_path_(db_path), source_skill_id_(source_skill_id)
    , refresh_(refresh) {}

void CloneSkillCommand::redo() {
    if (first_redo_) {
        first_redo_ = false;
        created_skill_id_ = clone_skill(data_, db_path_, source_skill_id_);
        // Find the cloned root
        for (const auto& s : data_.skills)
            if (s.skill_id == created_skill_id_) {
                skill_snapshot_ = s;
                cloned_root_id_ = s.behavior_id;
                break;
            }
        snapshot_created(data_, cloned_root_id_, created_behaviors_, created_params_);
        return;
    }
    insert_behaviors(data_, db_path_, created_behaviors_, created_params_);
    insert_skill_rows(data_, db_path_, skill_snapshot_, rows_);
    if (refresh_) refresh_(0);
}

void CloneSkillCommand::undo() {
    rows_ = delete_skill(data_, db_path_, created_skill_id_);
    delete_snapshot(data_, db_path_, created_behaviors_);
    if (refresh_) refresh_(0);
}

// ===========================================================================
// 9. LoadTemplateCommand
// ===========================================================================

LoadTemplateCommand::LoadTemplateCommand(
    CdClientData& data, const std::string& db_path,
    const std::string& template_path, RefreshCallback refresh)
    : QUndoCommand(QString("Load template"))
    , data_(data), db_path_(db_path), template_path_(template_path)
    , refresh_(refresh) {}

void LoadTemplateCommand::redo() {
    if (first_redo_) {
        first_redo_ = false;
        created_root_id_ = load_template(data_, db_path_, template_path_);
        snapshot_created(data_, created_root_id_, created_behaviors_, created_params_);
        return;
    }
    insert_behaviors(data_, db_path_, created_behaviors_, created_params_);
    if (refresh_) refresh_(created_root_id_);
}

void LoadTemplateCommand::undo() {
    delete_snapshot(data_, db_path_, created_behaviors_);
    if (refresh_) refresh_(0);
}

// ===========================================================================
// 10. CowEditCommand
// ===========================================================================

CowEditCommand::CowEditCommand(
    CdClientData& data, const std::string& db_path,
    int skill_id, int behavior_id, const QString& what,
    std::vector<ParamEdit> params, std::optional<EffectEdit> effect,
    RefreshCallback refresh)
    : QUndoCommand(QString("%1 (copy-on-write)").arg(what))
    , data_(data), db_path_(db_path), skill_id_(skill_id), behavior_id_(behavior_id)
    , params_(std::move(params)), effect_(std::move(effect)), refresh_(refresh) {}

void CowEditCommand::redo() {
    if (!first_redo_) {
        insert_behaviors(data_, db_path_, created_behaviors_, created_params_);
        for (const auto& r : rewired_) save_parameter(data_, db_path_, r.parent_id, r.param_name, r.new_value);
        if (new_root_) set_skill_root(data_, db_path_, skill_id_, new_root_);
        if (refresh_) refresh_(edited_id_);
        return;
    }
    first_redo_ = false;

    const auto tree = data_.skill_tree(skill_id_);
    for (const auto& s : data_.skills)
        if (s.skill_id == skill_id_) old_root_ = s.behavior_id;
    // Nothing shared: copy just this behavior (Force Copy-on-Write).
    auto roots = plan_edit(data_, skill_id_, behavior_id_).clone;
    if (roots.empty()) roots.push_back(behavior_id_);
    const auto copies = clone_behaviors(data_, db_path_, roots);
    edited_id_ = copies.at(behavior_id_);

    // The rest of this skill now uses the copies. What was copied keeps its old values:
    // those belong to the other skills.
    for (int id : tree) {
        if (copies.count(id)) continue;
        auto pit = data_.params.find(id);
        if (pit == data_.params.end()) continue;
        for (const auto& p : pit->second) {
            auto it = copies.find(static_cast<int>(p.value));
            if (it != copies.end() && data_.ref_kind(p) != ParamRef::None)
                rewired_.push_back({id, p.parameter_id, p.value, static_cast<double>(it->second)});
        }
    }
    for (const auto& r : rewired_) save_parameter(data_, db_path_, r.parent_id, r.param_name, r.new_value);
    if (auto it = copies.find(old_root_); it != copies.end()) {
        new_root_ = it->second;
        set_skill_root(data_, db_path_, skill_id_, new_root_);
    }

    for (const auto& e : params_) {
        if (e.value) save_parameter(data_, db_path_, edited_id_, e.name, *e.value);
        else delete_parameter(data_, db_path_, edited_id_, e.name);
    }
    if (effect_) save_effect(data_, db_path_, edited_id_, effect_->id, effect_->handle);

    for (const auto& [old_id, new_id] : copies) {
        created_behaviors_.push_back(data_.behaviors.at(new_id));
        auto pit = data_.params.find(new_id);
        if (pit != data_.params.end()) created_params_[new_id] = pit->second;
    }
}

void CowEditCommand::undo() {
    for (const auto& r : rewired_) save_parameter(data_, db_path_, r.parent_id, r.param_name, r.old_value);
    if (new_root_) set_skill_root(data_, db_path_, skill_id_, old_root_);
    delete_snapshot(data_, db_path_, created_behaviors_);
    if (refresh_) refresh_(behavior_id_);
}

// ===========================================================================
// 12. AddDynamicParamCommand
// ===========================================================================

AddDynamicParamCommand::AddDynamicParamCommand(
    CdClientData& data, const std::string& db_path,
    int behavior_id,
    const std::vector<std::string>& param_names,
    RefreshCallback refresh)
    : QUndoCommand(QString("Add %1").arg(QString::fromStdString(
          param_names.empty() ? "" : param_names[0])))
    , data_(data), db_path_(db_path), behavior_id_(behavior_id)
    , param_names_(param_names), refresh_(refresh) {}

void AddDynamicParamCommand::redo() {
    if (first_redo_) { first_redo_ = false; return; }
    for (const auto& name : param_names_)
        save_parameter(data_, db_path_, behavior_id_, name, 0.0);
    if (refresh_) refresh_(behavior_id_);
}

void AddDynamicParamCommand::undo() {
    for (const auto& name : param_names_)
        delete_parameter(data_, db_path_, behavior_id_, name);
    if (refresh_) refresh_(behavior_id_);
}

// ===========================================================================
// 13. RemoveDynamicParamCommand
// ===========================================================================

RemoveDynamicParamCommand::RemoveDynamicParamCommand(
    CdClientData& data, const std::string& db_path,
    int behavior_id,
    const std::vector<std::string>& param_names,
    RefreshCallback refresh)
    : QUndoCommand(QString("Remove %1").arg(QString::fromStdString(
          param_names.empty() ? "" : param_names[0])))
    , data_(data), db_path_(db_path), behavior_id_(behavior_id)
    , param_names_(param_names), refresh_(refresh) {}

void RemoveDynamicParamCommand::redo() {
    if (first_redo_) {
        first_redo_ = false;
        // Snapshot old values before deleting
        old_values_.resize(param_names_.size());
        auto pit = data_.params.find(behavior_id_);
        if (pit != data_.params.end()) {
            for (size_t i = 0; i < param_names_.size(); ++i)
                for (const auto& p : pit->second)
                    if (p.parameter_id == param_names_[i])
                        { old_values_[i] = p.value; break; }
        }
    }
    for (const auto& name : param_names_)
        delete_parameter(data_, db_path_, behavior_id_, name);
    if (refresh_) refresh_(behavior_id_);
}

void RemoveDynamicParamCommand::undo() {
    for (size_t i = 0; i < param_names_.size(); ++i) {
        if (!old_values_[i]) continue;  // it was not there
        BehaviorParameter bp;
        bp.behavior_id = behavior_id_;
        bp.parameter_id = param_names_[i];
        bp.value = *old_values_[i];
        insert_parameter_raw(data_, db_path_, bp);
    }
    if (refresh_) refresh_(behavior_id_);
}

// ===========================================================================
// 14. AddObjectSkillCommand
// ===========================================================================

AddObjectSkillCommand::AddObjectSkillCommand(
    CdClientData& data, const std::string& db_path,
    int object_template, int skill_id, int cast_on_type,
    RefreshCallback refresh)
    : QUndoCommand(QString("Add skill %1 to LOT %2").arg(skill_id).arg(object_template))
    , data_(data), db_path_(db_path), refresh_(refresh)
{
    os_.object_template = object_template;
    os_.skill_id = skill_id;
    os_.cast_on_type = cast_on_type;
}

void AddObjectSkillCommand::redo() {
    insert_object_skill(data_, db_path_, os_);
    if (refresh_) refresh_(0);
}

void AddObjectSkillCommand::undo() {
    delete_object_skill(data_, db_path_, os_.object_template, os_.skill_id);
    if (refresh_) refresh_(0);
}

// ===========================================================================
// 15. RemoveObjectSkillCommand
// ===========================================================================

RemoveObjectSkillCommand::RemoveObjectSkillCommand(
    CdClientData& data, const std::string& db_path,
    int object_template, int skill_id,
    RefreshCallback refresh)
    : QUndoCommand(QString("Remove skill %1 from LOT %2").arg(skill_id).arg(object_template))
    , data_(data), db_path_(db_path), refresh_(refresh)
{
    // Snapshot the current castOnType for undo restoration
    snapshot_.object_template = object_template;
    snapshot_.skill_id = skill_id;
    snapshot_.cast_on_type = 0;
    auto it = data.object_skills.find(object_template);
    if (it != data.object_skills.end())
        for (const auto& o : it->second)
            if (o.skill_id == skill_id) { snapshot_.cast_on_type = o.cast_on_type; break; }
}

void RemoveObjectSkillCommand::redo() {
    rows_ = delete_object_skill(data_, db_path_, snapshot_.object_template, snapshot_.skill_id);
    if (refresh_) refresh_(0);
}

void RemoveObjectSkillCommand::undo() {
    insert_object_skill_rows(data_, db_path_, snapshot_, rows_);
    if (refresh_) refresh_(0);
}

// ===========================================================================
// 16. EditObjectSkillCastTypeCommand
// ===========================================================================

EditObjectSkillCastTypeCommand::EditObjectSkillCastTypeCommand(
    CdClientData& data, const std::string& db_path,
    int object_template, int skill_id,
    int old_cast_on_type, int new_cast_on_type,
    RefreshCallback refresh)
    : QUndoCommand(QString("Change castOnType for skill %1 on LOT %2")
          .arg(skill_id).arg(object_template))
    , data_(data), db_path_(db_path)
    , object_template_(object_template), skill_id_(skill_id)
    , old_cast_on_type_(old_cast_on_type), new_cast_on_type_(new_cast_on_type)
    , refresh_(refresh) {}

void EditObjectSkillCastTypeCommand::redo() {
    if (first_redo_) { first_redo_ = false; return; }
    update_object_skill_cast_type(data_, db_path_, object_template_, skill_id_, new_cast_on_type_);
    if (refresh_) refresh_(0);
}

void EditObjectSkillCastTypeCommand::undo() {
    update_object_skill_cast_type(data_, db_path_, object_template_, skill_id_, old_cast_on_type_);
    if (refresh_) refresh_(0);
}

bool EditObjectSkillCastTypeCommand::mergeWith(const QUndoCommand* other) {
    auto* o = static_cast<const EditObjectSkillCastTypeCommand*>(other);
    if (o->object_template_ != object_template_ || o->skill_id_ != skill_id_) return false;
    new_cast_on_type_ = o->new_cast_on_type_;
    return true;
}

} // namespace skill_editor
