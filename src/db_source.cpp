#include "db_source.h"
#include "embedded_schema.h"

#include <sqlite3.h>
#include <nlohmann/json.hpp>
#include <QCoreApplication>
#include <QMessageBox>
#include <QTimer>
#include <stdexcept>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <unordered_set>

namespace skill_editor {

// ---------------------------------------------------------------------------
// CdClientData helpers
// ---------------------------------------------------------------------------

std::string CdClientData::behavior_type_name(int behavior_id) const {
    auto bit = behaviors.find(behavior_id);
    if (bit == behaviors.end()) return "???";
    auto nit = template_names.find(bit->second.template_id);
    if (nit == template_names.end()) return "Unknown(" + std::to_string(bit->second.template_id) + ")";
    return nit->second.name;
}

std::vector<std::pair<std::string, int>> CdClientData::child_behaviors(int behavior_id) const {
    // Only parameters whose NAME is a known forward behavior reference should be
    // treated as child links. Back-references (End→Start, AlterChainDelay→Chain)
    // are excluded to prevent visual cycles in the tree.
    std::vector<std::pair<std::string, int>> children;
    auto pit = params.find(behavior_id);
    if (pit == params.end()) return children;

    for (const auto& p : pit->second) {
        if (ref_kind(p) != ParamRef::Child) continue;
        int child_id = static_cast<int>(p.value);
        if (child_id > 0 && behaviors.count(child_id)) {
            children.emplace_back(p.parameter_id, child_id);
        }
    }
    std::sort(children.begin(), children.end());
    return children;
}

ParamRef CdClientData::ref_kind(const BehaviorParameter& p) const {
    auto it = behaviors.find(p.behavior_id);
    return it == behaviors.end() ? ParamRef::None : param_ref(it->second.template_id, p.parameter_id);
}

std::unordered_set<int> CdClientData::skill_tree(int skill_id) const {
    std::unordered_set<int> tree;
    std::vector<int> queue;
    for (const auto& s : skills)
        if (s.skill_id == skill_id && behaviors.count(s.behavior_id)) queue.push_back(s.behavior_id);
    while (!queue.empty()) {
        const int id = queue.back();
        queue.pop_back();
        if (!tree.insert(id).second) continue;
        for (const auto& [name, child] : child_behaviors(id)) queue.push_back(child);
    }
    return tree;
}

// ---------------------------------------------------------------------------
// SQLite loader
// ---------------------------------------------------------------------------

namespace {

struct SqliteDeleter {
    void operator()(sqlite3* db) { sqlite3_close(db); }
    void operator()(sqlite3_stmt* stmt) { sqlite3_finalize(stmt); }
};

using SqliteDb = std::unique_ptr<sqlite3, SqliteDeleter>;
using SqliteStmt = std::unique_ptr<sqlite3_stmt, SqliteDeleter>;

SqliteStmt prepare(sqlite3* db, const char* sql) {
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw std::runtime_error(std::string("SQL error: ") + sqlite3_errmsg(db));
    }
    return SqliteStmt(raw);
}

std::string col_text(sqlite3_stmt* s, int col) {
    auto p = sqlite3_column_text(s, col);
    return p ? std::string(reinterpret_cast<const char*>(p)) : "";
}

// Every write goes through these two, so a database that cannot be written to gives an
// error instead of an edit that only looks saved.
SqliteDb open_for_writing(const std::string& path) {
    sqlite3* raw = nullptr;
    const int rc = sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
    SqliteDb db(raw);
    if (rc != SQLITE_OK) throw std::runtime_error("Cannot open database for writing: " + path);
    sqlite3_busy_timeout(raw, 2000);
    return db;
}

void run(sqlite3* db, sqlite3_stmt* stmt) {
    if (sqlite3_step(stmt) != SQLITE_DONE)
        throw std::runtime_error(std::string("Cannot write to the database: ") + sqlite3_errmsg(db));
}

// Everything between construction and commit() is saved together, or not at all.
class Transaction {
public:
    explicit Transaction(sqlite3* db) : db_(db) { exec("BEGIN IMMEDIATE"); }
    ~Transaction() { if (!done_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    void commit() { exec("COMMIT"); done_ = true; }

private:
    void exec(const char* sql) {
        if (sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string("Cannot write to the database: ") + sqlite3_errmsg(db_));
    }
    sqlite3* db_;
    bool done_ = false;
};

std::vector<SqlRow> read_rows(sqlite3* db, const std::string& sql, const std::vector<int>& args) {
    auto stmt = prepare(db, sql.c_str());
    for (size_t i = 0; i < args.size(); ++i) sqlite3_bind_int(stmt.get(), static_cast<int>(i) + 1, args[i]);
    std::vector<SqlRow> rows;
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        SqlRow row;
        for (int c = 0; c < sqlite3_column_count(stmt.get()); ++c) {
            row.columns.emplace_back(sqlite3_column_name(stmt.get(), c));
            switch (sqlite3_column_type(stmt.get(), c)) {
                case SQLITE_INTEGER: row.values.emplace_back(static_cast<int64_t>(sqlite3_column_int64(stmt.get(), c))); break;
                case SQLITE_FLOAT: row.values.emplace_back(sqlite3_column_double(stmt.get(), c)); break;
                case SQLITE_NULL: row.values.emplace_back(std::monostate{}); break;
                default: row.values.emplace_back(col_text(stmt.get(), c)); break;
            }
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

void insert_row(sqlite3* db, const std::string& table, const SqlRow& row) {
    std::string names, marks;
    for (size_t i = 0; i < row.columns.size(); ++i) {
        names += (i ? ", \"" : "\"") + row.columns[i] + "\"";
        marks += i ? ", ?" : "?";
    }
    auto stmt = prepare(db, ("INSERT INTO " + table + " (" + names + ") VALUES (" + marks + ")").c_str());
    for (size_t i = 0; i < row.values.size(); ++i) {
        const int at = static_cast<int>(i) + 1;
        if (auto* v = std::get_if<int64_t>(&row.values[i])) sqlite3_bind_int64(stmt.get(), at, *v);
        else if (auto* d = std::get_if<double>(&row.values[i])) sqlite3_bind_double(stmt.get(), at, *d);
        else if (auto* t = std::get_if<std::string>(&row.values[i])) sqlite3_bind_text(stmt.get(), at, t->c_str(), -1, SQLITE_TRANSIENT);
    }
    run(db, stmt.get());
}

void insert_behavior_row(sqlite3* db, const BehaviorTemplate& bt) {
    auto stmt = prepare(db,
        "INSERT INTO BehaviorTemplate (behaviorID, templateID, effectID, effectHandle) "
        "VALUES (?, ?, ?, ?)");
    sqlite3_bind_int(stmt.get(), 1, bt.behavior_id);
    sqlite3_bind_int(stmt.get(), 2, bt.template_id);
    sqlite3_bind_int(stmt.get(), 3, bt.effect_id);
    if (!bt.null_handle)
        sqlite3_bind_text(stmt.get(), 4, bt.effect_handle.c_str(), -1, SQLITE_TRANSIENT);
    run(db, stmt.get());
}

void insert_parameter_row(sqlite3* db, const BehaviorParameter& bp) {
    auto stmt = prepare(db,
        "INSERT INTO BehaviorParameter (behaviorID, parameterID, value) VALUES (?, ?, ?)");
    sqlite3_bind_int(stmt.get(), 1, bp.behavior_id);
    sqlite3_bind_text(stmt.get(), 2, bp.parameter_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(stmt.get(), 3, bp.value);
    run(db, stmt.get());
}

} // anonymous namespace

CdClientData load_from_sqlite(const std::string& path) {
    sqlite3* raw_db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &raw_db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        throw std::runtime_error("Cannot open SQLite: " + path);
    }
    SqliteDb db(raw_db);
    CdClientData data;

    // BehaviorTemplateName
    {
        auto stmt = prepare(db.get(),
            "SELECT templateID, name FROM BehaviorTemplateName");
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            BehaviorTemplateName tn;
            tn.template_id = sqlite3_column_int(stmt.get(), 0);
            tn.name = col_text(stmt.get(), 1);
            data.template_names[tn.template_id] = std::move(tn);
        }
    }

    // BehaviorTemplate
    {
        auto stmt = prepare(db.get(),
            "SELECT behaviorID, templateID, effectID, effectHandle FROM BehaviorTemplate");
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            BehaviorTemplate bt;
            bt.behavior_id = sqlite3_column_int(stmt.get(), 0);
            bt.template_id = sqlite3_column_int(stmt.get(), 1);
            bt.effect_id = sqlite3_column_int(stmt.get(), 2);
            bt.effect_handle = col_text(stmt.get(), 3);
            bt.null_handle = sqlite3_column_type(stmt.get(), 3) == SQLITE_NULL;
            data.behaviors[bt.behavior_id] = std::move(bt);
        }
    }

    // BehaviorParameter
    {
        auto stmt = prepare(db.get(),
            "SELECT behaviorID, parameterID, value FROM BehaviorParameter");
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            BehaviorParameter bp;
            bp.behavior_id = sqlite3_column_int(stmt.get(), 0);
            bp.parameter_id = col_text(stmt.get(), 1);
            bp.value = sqlite3_column_double(stmt.get(), 2);
            data.params[bp.behavior_id].push_back(std::move(bp));
        }
    }

    // SkillBehavior
    {
        auto stmt = prepare(db.get(),
            "SELECT skillID, behaviorID, imaginationcost, cooldown, cooldowngroup, "
            "skillIcon, gate_version FROM SkillBehavior");
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            SkillBehavior sb;
            sb.skill_id = sqlite3_column_int(stmt.get(), 0);
            sb.behavior_id = sqlite3_column_int(stmt.get(), 1);
            sb.imagination_cost = sqlite3_column_int(stmt.get(), 2);
            sb.cooldown = sqlite3_column_double(stmt.get(), 3);
            sb.cooldown_group = sqlite3_column_int(stmt.get(), 4);
            sb.skill_icon = sqlite3_column_int(stmt.get(), 5);
            sb.gate_version = col_text(stmt.get(), 6);
            data.skills.push_back(std::move(sb));
        }
    }

    // Sort skills by ID
    std::sort(data.skills.begin(), data.skills.end(),
              [](const auto& a, const auto& b) { return a.skill_id < b.skill_id; });

    // ObjectSkills — which objects use which skills
    {
        auto stmt = prepare(db.get(),
            "SELECT objectTemplate, skillID, castOnType FROM ObjectSkills");
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            ObjectSkill os;
            os.object_template = sqlite3_column_int(stmt.get(), 0);
            os.skill_id = sqlite3_column_int(stmt.get(), 1);
            os.cast_on_type = sqlite3_column_int(stmt.get(), 2);
            data.skill_objects[os.skill_id].push_back(os);
            data.object_skills[os.object_template].push_back(os);
        }
    }

    // Object names from Objects table
    {
        auto stmt = prepare(db.get(),
            "SELECT id, name FROM Objects");
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            int id = sqlite3_column_int(stmt.get(), 0);
            data.object_names[id] = col_text(stmt.get(), 1);
        }
    }

    return data;
}

// ---------------------------------------------------------------------------
// Create / clone / template operations
// ---------------------------------------------------------------------------

static int next_id(sqlite3* db, const char* table, const char* id_col) {
    char sql[256];
    snprintf(sql, sizeof(sql), "SELECT MAX(%s) FROM %s", id_col, table);
    sqlite3_stmt* raw = nullptr;
    sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    SqliteStmt stmt(raw);
    if (sqlite3_step(stmt.get()) == SQLITE_ROW)
        return sqlite3_column_int(stmt.get(), 0) + 1;
    return 1;
}

int create_behavior(CdClientData& data, const std::string& db_path, int template_id) {
    SqliteDb db = open_for_writing(db_path);

    int new_id = next_id(db.get(), "BehaviorTemplate", "behaviorID");

    auto stmt = prepare(db.get(),
        "INSERT INTO BehaviorTemplate (behaviorID, templateID, effectID, effectHandle) "
        "VALUES (?, ?, 0, '')");
    sqlite3_bind_int(stmt.get(), 1, new_id);
    sqlite3_bind_int(stmt.get(), 2, template_id);
    run(db.get(), stmt.get());

    BehaviorTemplate bt;
    bt.behavior_id = new_id;
    bt.template_id = template_id;
    data.behaviors[new_id] = bt;

    return new_id;
}

int create_skill(CdClientData& data, const std::string& db_path, int root_behavior_id,
                 int imagination_cost, double cooldown) {
    SqliteDb db = open_for_writing(db_path);

    int new_id = next_id(db.get(), "SkillBehavior", "skillID");

    auto stmt = prepare(db.get(),
        "INSERT INTO SkillBehavior (skillID, behaviorID, imaginationcost, cooldown, "
        "cooldowngroup, inNpcEditor, skillIcon, locStatus) "
        "VALUES (?, ?, ?, ?, 0, 0, 0, 0)");
    sqlite3_bind_int(stmt.get(), 1, new_id);
    sqlite3_bind_int(stmt.get(), 2, root_behavior_id);
    sqlite3_bind_int(stmt.get(), 3, imagination_cost);
    sqlite3_bind_double(stmt.get(), 4, cooldown);
    run(db.get(), stmt.get());

    SkillBehavior sb;
    sb.skill_id = new_id;
    sb.behavior_id = root_behavior_id;
    sb.imagination_cost = imagination_cost;
    sb.cooldown = cooldown;
    data.skills.push_back(sb);
    std::sort(data.skills.begin(), data.skills.end(),
              [](const auto& a, const auto& b) { return a.skill_id < b.skill_id; });

    return new_id;
}

// Give new behaviors their IDs, save them together, then add them to the data. `nodes`
// hold the old IDs.
static std::unordered_map<int, int> insert_copies(
    CdClientData& data, sqlite3* db,
    std::vector<std::pair<BehaviorTemplate, std::vector<BehaviorParameter>>> nodes) {
    std::unordered_map<int, int> id_map;
    Transaction t(db);
    int next = next_id(db, "BehaviorTemplate", "behaviorID");
    for (const auto& [bt, params] : nodes) id_map[bt.behavior_id] = next++;
    for (auto& [bt, params] : nodes) {
        bt.behavior_id = id_map[bt.behavior_id];
        insert_behavior_row(db, bt);
        for (auto& p : params) {
            p.behavior_id = bt.behavior_id;
            // Only real references move to the copies. A plain number that happens to
            // equal a behavior's ID stays a number.
            if (param_ref(bt.template_id, p.parameter_id) != ParamRef::None) {
                auto it = id_map.find(static_cast<int>(p.value));
                if (it != id_map.end()) p.value = it->second;
            }
            insert_parameter_row(db, p);
        }
    }
    t.commit();
    for (auto& [bt, params] : nodes) {
        data.behaviors[bt.behavior_id] = bt;
        if (!params.empty()) data.params[bt.behavior_id] = std::move(params);
    }
    return id_map;
}

std::unordered_map<int, int> clone_behaviors(CdClientData& data, const std::string& db_path,
                                             const std::vector<int>& roots) {
    std::vector<std::pair<BehaviorTemplate, std::vector<BehaviorParameter>>> nodes;
    std::unordered_set<int> seen;
    std::function<void(int)> add = [&](int id) {
        auto bit = data.behaviors.find(id);
        if (bit == data.behaviors.end() || !seen.insert(id).second) return;
        auto pit = data.params.find(id);
        nodes.emplace_back(bit->second, pit != data.params.end() ? pit->second : std::vector<BehaviorParameter>{});
        for (const auto& [name, child] : data.child_behaviors(id)) add(child);
    };
    for (int root : roots) add(root);
    SqliteDb db = open_for_writing(db_path);
    return insert_copies(data, db.get(), std::move(nodes));
}

int clone_subtree(CdClientData& data, const std::string& db_path, int source_behavior_id) {
    if (!data.behaviors.count(source_behavior_id))
        throw std::runtime_error("Behavior " + std::to_string(source_behavior_id) + " does not exist");
    return clone_behaviors(data, db_path, {source_behavior_id}).at(source_behavior_id);
}

int clone_skill(CdClientData& data, const std::string& db_path, int source_skill_id) {
    auto source = std::find_if(data.skills.begin(), data.skills.end(),
                               [&](const auto& s) { return s.skill_id == source_skill_id; });
    if (source == data.skills.end())
        throw std::runtime_error("Skill " + std::to_string(source_skill_id) + " does not exist");
    SkillBehavior sb = *source;

    std::vector<SqlRow> rows;
    {
        SqliteDb db = open_for_writing(db_path);
        rows = read_rows(db.get(), "SELECT * FROM SkillBehavior WHERE skillID = ? LIMIT 1", {source_skill_id});
        sb.skill_id = next_id(db.get(), "SkillBehavior", "skillID");
    }
    if (rows.empty()) throw std::runtime_error("Skill " + std::to_string(source_skill_id) + " is not in the database");
    sb.behavior_id = clone_subtree(data, db_path, sb.behavior_id);
    // Copy the whole row: icon, cooldown group, UI bonuses and all.
    for (size_t i = 0; i < rows[0].columns.size(); ++i) {
        if (rows[0].columns[i] == "skillID") rows[0].values[i] = static_cast<int64_t>(sb.skill_id);
        if (rows[0].columns[i] == "behaviorID") rows[0].values[i] = static_cast<int64_t>(sb.behavior_id);
    }
    insert_skill_rows(data, db_path, sb, rows);
    return sb.skill_id;
}

EditPlan plan_edit(const CdClientData& data, int skill_id, int behavior_id) {
    EditPlan plan;
    const auto tree = data.skill_tree(skill_id);
    plan.in_skill = tree.count(behavior_id) != 0;

    int root = 0;
    std::unordered_set<int> shared;
    for (const auto& s : data.skills) {
        if (s.skill_id == skill_id) root = s.behavior_id;
        else if (tree.count(s.behavior_id)) shared.insert(s.behavior_id);
        if (s.skill_id != skill_id && s.behavior_id == behavior_id) plan.used_elsewhere = true;
    }
    std::unordered_map<int, std::vector<int>> parents;  // within the skill
    for (const auto& [id, params] : data.params)
        for (const auto& [name, child] : data.child_behaviors(id)) {
            if (tree.count(id)) parents[child].push_back(id);
            else if (tree.count(child)) shared.insert(child);
            if (child == behavior_id && !tree.count(id)) plan.used_elsewhere = true;
        }
    if (!plan.in_skill) return plan;

    // Whatever a shared behavior casts is shared too.
    std::vector<int> queue(shared.begin(), shared.end());
    while (!queue.empty()) {
        const int id = queue.back();
        queue.pop_back();
        for (const auto& [name, child] : data.child_behaviors(id))
            if (shared.insert(child).second) queue.push_back(child);
    }
    if (!shared.count(behavior_id)) return plan;
    plan.used_elsewhere = true;

    std::unordered_set<int> roots, copied;
    // The topmost shared behaviors on every way from the skill's root to `id`.
    auto add_above = [&](int id) {
        std::unordered_set<int> seen;
        std::vector<int> up = {id};
        while (!up.empty()) {
            const int at = up.back();
            up.pop_back();
            if (!seen.insert(at).second) continue;
            if (at == root) roots.insert(at);
            for (int parent : parents[at]) {
                if (shared.count(parent)) up.push_back(parent);
                else roots.insert(at);
            }
        }
    };
    auto copy_below = [&] {
        std::vector<int> down(roots.begin(), roots.end());
        while (!down.empty()) {
            const int at = down.back();
            down.pop_back();
            if (!copied.insert(at).second) continue;
            for (const auto& [name, child] : data.child_behaviors(at)) down.push_back(child);
        }
    };
    add_above(behavior_id);
    // Other shared behaviors of the skill that refer to something copied need a copy as
    // well: they must be pointed at it, and other skills use the originals. An End, for
    // one, only works with the Start it names.
    for (size_t before = 0; before != roots.size();) {
        before = roots.size();
        copied.clear();
        copy_below();
        for (int id : shared) {
            if (copied.count(id)) continue;
            auto pit = data.params.find(id);
            if (pit == data.params.end()) continue;
            for (const auto& p : pit->second)
                if (data.ref_kind(p) != ParamRef::None && copied.count(static_cast<int>(p.value))) add_above(id);
        }
    }
    plan.clone.assign(roots.begin(), roots.end());
    std::sort(plan.clone.begin(), plan.clone.end());
    return plan;
}

void set_skill_root(CdClientData& data, const std::string& db_path, int skill_id, int behavior_id) {
    SqliteDb db = open_for_writing(db_path);
    auto stmt = prepare(db.get(), "UPDATE SkillBehavior SET behaviorID = ? WHERE skillID = ?");
    sqlite3_bind_int(stmt.get(), 1, behavior_id);
    sqlite3_bind_int(stmt.get(), 2, skill_id);
    run(db.get(), stmt.get());
    for (auto& s : data.skills)
        if (s.skill_id == skill_id) s.behavior_id = behavior_id;
}

// ---------------------------------------------------------------------------
// Delete operations
// ---------------------------------------------------------------------------

void delete_behaviors(CdClientData& data, const std::string& db_path, const std::vector<int>& ids) {
    if (ids.empty()) return;
    std::string list;
    for (int id : ids) list += (list.empty() ? "" : ",") + std::to_string(id);
    SqliteDb db = open_for_writing(db_path);
    Transaction t(db.get());
    for (const char* table : {"BehaviorTemplate", "BehaviorParameter"}) {
        auto stmt = prepare(db.get(), (std::string("DELETE FROM ") + table + " WHERE behaviorID IN (" + list + ")").c_str());
        run(db.get(), stmt.get());
    }
    t.commit();
    for (int id : ids) {
        data.behaviors.erase(id);
        data.params.erase(id);
    }
}

void delete_behavior(CdClientData& data, const std::string& db_path, int behavior_id) {
    delete_behaviors(data, db_path, {behavior_id});
}

void insert_behaviors(CdClientData& data, const std::string& db_path,
                      const std::vector<BehaviorTemplate>& behaviors,
                      const std::unordered_map<int, std::vector<BehaviorParameter>>& params) {
    SqliteDb db = open_for_writing(db_path);
    Transaction t(db.get());
    for (const auto& bt : behaviors) insert_behavior_row(db.get(), bt);
    for (const auto& [id, list] : params)
        for (const auto& p : list) insert_parameter_row(db.get(), p);
    t.commit();
    for (const auto& bt : behaviors) data.behaviors[bt.behavior_id] = bt;
    for (const auto& [id, list] : params) data.params[id] = list;
}

std::vector<SqlRow> delete_skill(CdClientData& data, const std::string& db_path, int skill_id) {
    SqliteDb db = open_for_writing(db_path);
    auto rows = read_rows(db.get(), "SELECT * FROM SkillBehavior WHERE skillID = ?", {skill_id});

    {
        auto stmt = prepare(db.get(), "DELETE FROM SkillBehavior WHERE skillID = ?");
        sqlite3_bind_int(stmt.get(), 1, skill_id);
        run(db.get(), stmt.get());
    }

    data.skills.erase(
        std::remove_if(data.skills.begin(), data.skills.end(),
                        [skill_id](const auto& s) { return s.skill_id == skill_id; }),
        data.skills.end());
    return rows;
}

// ---------------------------------------------------------------------------
// Raw insert/delete helpers for undo/redo
// ---------------------------------------------------------------------------

void insert_behavior_raw(CdClientData& data, const std::string& db_path,
                         const BehaviorTemplate& bt) {
    SqliteDb db = open_for_writing(db_path);
    insert_behavior_row(db.get(), bt);
    data.behaviors[bt.behavior_id] = bt;
}

void insert_parameter_raw(CdClientData& data, const std::string& db_path,
                          const BehaviorParameter& bp) {
    SqliteDb db = open_for_writing(db_path);
    insert_parameter_row(db.get(), bp);
    data.params[bp.behavior_id].push_back(bp);
}

void insert_skill_rows(CdClientData& data, const std::string& db_path,
                       const SkillBehavior& sb, const std::vector<SqlRow>& rows) {
    SqliteDb db = open_for_writing(db_path);
    Transaction t(db.get());
    for (const auto& row : rows) insert_row(db.get(), "SkillBehavior", row);
    t.commit();
    data.skills.push_back(sb);
    std::sort(data.skills.begin(), data.skills.end(),
              [](const auto& a, const auto& b) { return a.skill_id < b.skill_id; });
}

void delete_parameter(CdClientData& data, const std::string& db_path,
                      int behavior_id, const std::string& parameter_id) {
    SqliteDb db = open_for_writing(db_path);

    auto stmt = prepare(db.get(),
        "DELETE FROM BehaviorParameter WHERE behaviorID = ? AND parameterID = ?");
    sqlite3_bind_int(stmt.get(), 1, behavior_id);
    sqlite3_bind_text(stmt.get(), 2, parameter_id.c_str(), -1, SQLITE_TRANSIENT);
    run(db.get(), stmt.get());

    auto it = data.params.find(behavior_id);
    if (it != data.params.end()) {
        auto& vec = it->second;
        vec.erase(std::remove_if(vec.begin(), vec.end(),
            [&](const auto& p) { return p.parameter_id == parameter_id; }),
            vec.end());
        if (vec.empty()) data.params.erase(it);
    }
}

// ---------------------------------------------------------------------------
// Object-skill CRUD
// ---------------------------------------------------------------------------

void insert_object_skill(CdClientData& data, const std::string& db_path,
                         const ObjectSkill& os) {
    SqliteDb db = open_for_writing(db_path);

    auto stmt = prepare(db.get(),
        "INSERT INTO ObjectSkills (objectTemplate, skillID, castOnType) VALUES (?, ?, ?)");
    sqlite3_bind_int(stmt.get(), 1, os.object_template);
    sqlite3_bind_int(stmt.get(), 2, os.skill_id);
    sqlite3_bind_int(stmt.get(), 3, os.cast_on_type);
    run(db.get(), stmt.get());

    data.skill_objects[os.skill_id].push_back(os);
    data.object_skills[os.object_template].push_back(os);
}

void insert_object_skill_rows(CdClientData& data, const std::string& db_path,
                              const ObjectSkill& os, const std::vector<SqlRow>& rows) {
    SqliteDb db = open_for_writing(db_path);
    Transaction t(db.get());
    for (const auto& row : rows) insert_row(db.get(), "ObjectSkills", row);
    t.commit();
    data.skill_objects[os.skill_id].push_back(os);
    data.object_skills[os.object_template].push_back(os);
}

std::vector<SqlRow> delete_object_skill(CdClientData& data, const std::string& db_path,
                                        int object_template, int skill_id) {
    SqliteDb db = open_for_writing(db_path);
    auto rows = read_rows(db.get(), "SELECT * FROM ObjectSkills WHERE objectTemplate = ? AND skillID = ?",
                          {object_template, skill_id});

    auto stmt = prepare(db.get(),
        "DELETE FROM ObjectSkills WHERE objectTemplate = ? AND skillID = ?");
    sqlite3_bind_int(stmt.get(), 1, object_template);
    sqlite3_bind_int(stmt.get(), 2, skill_id);
    run(db.get(), stmt.get());

    // Remove from skill_objects
    auto it = data.skill_objects.find(skill_id);
    if (it != data.skill_objects.end()) {
        auto& vec = it->second;
        vec.erase(std::remove_if(vec.begin(), vec.end(),
            [&](const auto& o) { return o.object_template == object_template; }),
            vec.end());
        if (vec.empty()) data.skill_objects.erase(it);
    }

    // Remove from object_skills
    auto it2 = data.object_skills.find(object_template);
    if (it2 != data.object_skills.end()) {
        auto& vec = it2->second;
        vec.erase(std::remove_if(vec.begin(), vec.end(),
            [&](const auto& o) { return o.skill_id == skill_id; }),
            vec.end());
        if (vec.empty()) data.object_skills.erase(it2);
    }
    return rows;
}

void update_object_skill_cast_type(CdClientData& data, const std::string& db_path,
                                   int object_template, int skill_id, int new_cast_on_type) {
    SqliteDb db = open_for_writing(db_path);

    auto stmt = prepare(db.get(),
        "UPDATE ObjectSkills SET castOnType = ? WHERE objectTemplate = ? AND skillID = ?");
    sqlite3_bind_int(stmt.get(), 1, new_cast_on_type);
    sqlite3_bind_int(stmt.get(), 2, object_template);
    sqlite3_bind_int(stmt.get(), 3, skill_id);
    run(db.get(), stmt.get());

    // Update in skill_objects
    auto it = data.skill_objects.find(skill_id);
    if (it != data.skill_objects.end())
        for (auto& o : it->second)
            if (o.object_template == object_template) { o.cast_on_type = new_cast_on_type; break; }

    // Update in object_skills
    auto it2 = data.object_skills.find(object_template);
    if (it2 != data.object_skills.end())
        for (auto& o : it2->second)
            if (o.skill_id == skill_id) { o.cast_on_type = new_cast_on_type; break; }
}

// ---------------------------------------------------------------------------
// Template save/load (JSON)
// ---------------------------------------------------------------------------

static nlohmann::json serialize_subtree(const CdClientData& data, int behavior_id,
                                        std::unordered_set<int>& visited) {
    visited.insert(behavior_id);
    nlohmann::json node = {{"id", behavior_id}, {"template", 0}, {"params", nlohmann::json::array()},
                           {"children", nlohmann::json::array()}};
    auto bit = data.behaviors.find(behavior_id);
    if (bit != data.behaviors.end()) {
        node["template"] = bit->second.template_id;
        node["effect_id"] = bit->second.effect_id;
        if (!bit->second.null_handle) node["effect_handle"] = bit->second.effect_handle;
    }
    auto pit = data.params.find(behavior_id);
    if (pit != data.params.end())
        for (const auto& p : pit->second)
            node["params"].push_back({{"name", p.parameter_id}, {"value", p.value}});
    for (const auto& [name, child] : data.child_behaviors(behavior_id))
        if (!visited.count(child)) node["children"].push_back(serialize_subtree(data, child, visited));
    return node;
}

void save_template(const CdClientData& data, int root_behavior_id,
                   const std::string& template_path) {
    std::unordered_set<int> visited;
    const std::string json = serialize_subtree(data, root_behavior_id, visited).dump(1);
    std::ofstream f(template_path);
    f << json;
    f.close();
    if (!f) throw std::runtime_error("Cannot write template: " + template_path);
}

int load_template(CdClientData& data, const std::string& db_path,
                  const std::string& template_path) {
    std::ifstream f(template_path);
    if (!f) throw std::runtime_error("Cannot read template: " + template_path);
    const auto root = nlohmann::json::parse(f);

    std::vector<std::pair<BehaviorTemplate, std::vector<BehaviorParameter>>> nodes;
    std::unordered_set<int> seen;
    // Older templates have no effect; those behaviors get none, as before.
    std::function<void(const nlohmann::json&)> add = [&](const nlohmann::json& n) {
        BehaviorTemplate bt;
        bt.behavior_id = n.at("id").get<int>();
        bt.template_id = n.at("template").get<int>();
        bt.effect_id = n.value("effect_id", 0);
        bt.effect_handle = n.value("effect_handle", std::string());
        bt.null_handle = !n.contains("effect_handle");
        if (!seen.insert(bt.behavior_id).second)
            throw std::runtime_error("Template lists behavior " + std::to_string(bt.behavior_id) + " twice");
        std::vector<BehaviorParameter> params;
        for (const auto& p : n.at("params"))
            params.push_back({bt.behavior_id, p.at("name").get<std::string>(), p.at("value").get<double>()});
        nodes.emplace_back(std::move(bt), std::move(params));
        for (const auto& child : n.at("children")) add(child);
    };
    add(root);
    const int root_id = root.at("id").get<int>();

    // Templates from older versions also hold behaviors nothing refers to. Leave those out.
    std::unordered_map<int, size_t> by_id;
    for (size_t i = 0; i < nodes.size(); ++i) by_id[nodes[i].first.behavior_id] = i;
    std::unordered_set<int> used;
    std::vector<int> queue = {root_id};
    while (!queue.empty()) {
        const int id = queue.back();
        queue.pop_back();
        if (!by_id.count(id) || !used.insert(id).second) continue;
        const auto& [bt, params] = nodes[by_id[id]];
        for (const auto& p : params)
            if (param_ref(bt.template_id, p.parameter_id) == ParamRef::Child) queue.push_back(static_cast<int>(p.value));
    }
    std::erase_if(nodes, [&](const auto& n) { return !used.count(n.first.behavior_id); });

    SqliteDb db = open_for_writing(db_path);
    return insert_copies(data, db.get(), std::move(nodes)).at(root_id);
}

// ---------------------------------------------------------------------------
// FDB loader (stub — TODO: use lu_assets FDB parser)
// ---------------------------------------------------------------------------

CdClientData load_from_fdb(const std::string& path) {
    // TODO: implement using FdbFile parser from lu_assets
    // For now, convert FDB to SQLite externally
    throw std::runtime_error("FDB loading not yet implemented — use fdb_converter to create SQLite first");
}

// ---------------------------------------------------------------------------
// Auto-detect
// ---------------------------------------------------------------------------

CdClientData load_cdclient(const std::string& path) {
    std::filesystem::path p(path);
    auto ext = p.extension().string();
    for (auto& c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));

    if (ext == ".sqlite" || ext == ".db") {
        return load_from_sqlite(path);
    }
    if (ext == ".fdb") {
        return load_from_fdb(path);
    }

    // Try SQLite first (magic: "SQLite format 3\000")
    std::ifstream f(path, std::ios::binary);
    char magic[16] = {};
    f.read(magic, 16);
    if (std::string(magic, 6) == "SQLite") {
        return load_from_sqlite(path);
    }

    throw std::runtime_error("Unknown CDClient format: " + path);
}

// ---------------------------------------------------------------------------
// Behavior schema — loaded from behavior_schema.json at runtime
// ---------------------------------------------------------------------------

// Find behavior_schema.json next to the executable
static std::string find_schema_path() {
    namespace fs = std::filesystem;
    fs::path exe_dir;
    if (QCoreApplication::instance())
        exe_dir = fs::path(QCoreApplication::applicationDirPath().toStdU16String());

    auto candidate = exe_dir / "behavior_schema.json";
    if (fs::exists(candidate)) return candidate.string();

    // Try current directory
    if (fs::exists("behavior_schema.json")) return "behavior_schema.json";

    // Try source directory (for development)
    candidate = fs::path(__FILE__).parent_path() / "behavior_schema.json";
    if (fs::exists(candidate)) return candidate.string();

    return {};
}

struct BehaviorSchema {
    std::unordered_map<std::string, std::vector<ParamDef>> params;
    std::unordered_map<std::string, std::vector<DynamicParamDef>> dynamic;
    std::unordered_map<int, std::string> names;         // template_id -> behavior name
    std::vector<std::pair<int, std::string>> back_refs; // template_id, param_name
    bool loaded = false;
};

static BehaviorSchema& schema() {
    static BehaviorSchema s;
    if (s.loaded) return s;
    s.loaded = true;

    std::string json_text;
    std::string path = find_schema_path();
    if (!path.empty()) {
        std::ifstream f(path);
        if (f.is_open()) {
            json_text.assign(std::istreambuf_iterator<char>(f),
                             std::istreambuf_iterator<char>());
        }
    }

    // Cloning and editing depend on the schema to tell references from numbers, so a file
    // that is missing or broken is replaced by the built-in one, never by an empty one.
    auto j = nlohmann::json::parse(json_text, nullptr, false);
    if (!j.is_object() || !j.contains("behaviors")) {
        const QString why = json_text.empty() ? "behavior_schema.json was not found next to the program."
                                              : "behavior_schema.json could not be read: it is not valid.";
        j = nlohmann::json::parse(EMBEDDED_BEHAVIOR_SCHEMA,
                                  EMBEDDED_BEHAVIOR_SCHEMA + EMBEDDED_BEHAVIOR_SCHEMA_LEN);
        // Deferred: Qt must not be asked for a window before QApplication exists.
        QTimer::singleShot(0, [why]() {
            QMessageBox::warning(nullptr, "Behavior Schema", why +
                "\n\nUsing the built-in schema. To use your own, put behavior_schema.json\n"
                "in the same folder as the skill_editor program.");
        });
    }

    {
        // behaviors — param entries can be:
        //   {"name": "...", "type": "..."}                    — static param
        //   {"name": "...", "type": "...", "back_ref": true}  — back-reference param
        //   {"prefix": "...", "type": "..."}                  — single dynamic param
        //   {"group": [{prefix, type}, ...]}                  — paired dynamic params
        for (const auto& [name, bdef] : j["behaviors"].items()) {
            int template_id = bdef.value("template_id", 0);
            std::vector<ParamDef> params;
            std::vector<DynamicParamDef> dyn;

            if (bdef.contains("params")) {
                for (const auto& p : bdef["params"]) {
                    if (p.contains("group")) {
                        DynamicParamDef dd;
                        for (const auto& m : p["group"])
                            dd.members.push_back({m["prefix"].get<std::string>(),
                                                  m["type"].get<std::string>()});
                        dyn.push_back(std::move(dd));
                    } else if (p.contains("prefix")) {
                        DynamicParamDef dd;
                        dd.members.push_back({p["prefix"].get<std::string>(),
                                              p["type"].get<std::string>()});
                        dyn.push_back(std::move(dd));
                    } else {
                        std::string unset;
                        if (p.contains("required"))
                            unset = p["required"].is_string() ? "required with " + p["required"].get<std::string>() : "required";
                        else if (p.contains("default"))
                            unset = p["default"].is_string() ? p["default"].get<std::string>() : p["default"].dump();
                        params.push_back({p["name"].get<std::string>(),
                                          p["type"].get<std::string>(), unset});
                        if (p.value("back_ref", false))
                            s.back_refs.emplace_back(template_id,
                                                     p["name"].get<std::string>());
                    }
                }
            }

            s.names[template_id] = name;
            s.params[name] = std::move(params);
            if (!dyn.empty())
                s.dynamic[name] = std::move(dyn);
        }
    }

    return s;
}

// Whether the client would take `name` for one of the numbered parameters: it looks for the
// prefix, so "behavior 1", "behavior1" and plain "behavior" all count.
static bool matches_prefix(const std::string& name, const std::string& prefix) {
    const size_t len = prefix.find_last_not_of(' ') + 1;
    if (name.compare(0, len, prefix, 0, len) != 0) return false;
    return std::all_of(name.begin() + static_cast<std::ptrdiff_t>(len), name.end(), [](unsigned char c) {
        return c == ' ' || c == '_' || (c >= '0' && c <= '9');
    });
}

std::string param_type(int template_id, const std::string& param_name) {
    const auto& s = schema();
    auto nit = s.names.find(template_id);
    if (nit == s.names.end()) return {};
    for (const auto& pd : s.params.at(nit->second))
        if (pd.name == param_name) return pd.type;
    auto dit = s.dynamic.find(nit->second);
    if (dit != s.dynamic.end())
        for (const auto& dd : dit->second)
            for (const auto& m : dd.members)
                if (matches_prefix(param_name, m.prefix)) return m.type;
    return {};
}

ParamRef param_ref(int template_id, const std::string& param_name) {
    for (const auto& [tid, pname] : schema().back_refs)
        if (tid == template_id && pname == param_name) return ParamRef::Back;
    return param_type(template_id, param_name) == "behavior" ? ParamRef::Child : ParamRef::None;
}

// Schema accessors — delegate to the JSON-loaded schema singleton.

const std::vector<ParamDef>& get_behavior_param_schema(const std::string& template_name) {
    static const std::vector<ParamDef> empty;
    const auto& s = schema();
    auto it = s.params.find(template_name);
    return it != s.params.end() ? it->second : empty;
}

const std::vector<DynamicParamDef>& get_behavior_dynamic_params(const std::string& template_name) {
    static const std::vector<DynamicParamDef> empty;
    const auto& s = schema();
    auto it = s.dynamic.find(template_name);
    return it != s.dynamic.end() ? it->second : empty;
}

// ---------------------------------------------------------------------------

int CdClientData::skill_ref_count(int behavior_id) const {
    int count = 0;
    for (const auto& s : skills)
        if (s.behavior_id == behavior_id) ++count;
    return count;
}

int CdClientData::behavior_ref_count(int behavior_id) const {
    int count = 0;
    for (const auto& [bid, pvec] : params) {
        // Count once per parent behavior, not once per parameter
        for (const auto& p : pvec) {
            if (static_cast<int>(p.value) == behavior_id &&
                ref_kind(p) != ParamRef::None) {
                ++count;
                break; // only count this parent once
            }
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// Write parameter to database
// ---------------------------------------------------------------------------

void save_parameter(CdClientData& data, const std::string& db_path,
                    int behavior_id, const std::string& parameter_id, double value) {
    // Update SQLite
    SqliteDb db = open_for_writing(db_path);

    // Upsert: try UPDATE first, INSERT if no rows affected
    {
        auto stmt = prepare(db.get(),
            "UPDATE BehaviorParameter SET value = ? WHERE behaviorID = ? AND parameterID = ?");
        sqlite3_bind_double(stmt.get(), 1, value);
        sqlite3_bind_int(stmt.get(), 2, behavior_id);
        sqlite3_bind_text(stmt.get(), 3, parameter_id.c_str(), -1, SQLITE_TRANSIENT);
        run(db.get(), stmt.get());

        if (sqlite3_changes(db.get()) == 0) {
            auto ins = prepare(db.get(),
                "INSERT INTO BehaviorParameter (behaviorID, parameterID, value) VALUES (?, ?, ?)");
            sqlite3_bind_int(ins.get(), 1, behavior_id);
            sqlite3_bind_text(ins.get(), 2, parameter_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_double(ins.get(), 3, value);
            run(db.get(), ins.get());
        }
    }

    // Update in-memory data
    auto& params = data.params[behavior_id];
    bool found = false;
    for (auto& p : params) {
        if (p.parameter_id == parameter_id) {
            p.value = value;
            found = true;
            break;
        }
    }
    if (!found) {
        BehaviorParameter bp;
        bp.behavior_id = behavior_id;
        bp.parameter_id = parameter_id;
        bp.value = value;
        params.push_back(std::move(bp));
    }
}

// ---------------------------------------------------------------------------
// Update effect on a behavior node
// ---------------------------------------------------------------------------

void save_effect(CdClientData& data, const std::string& db_path,
                 int behavior_id, int effect_id, const std::string& effect_handle) {
    SqliteDb db = open_for_writing(db_path);

    auto stmt = prepare(db.get(),
        "UPDATE BehaviorTemplate SET effectID = ?, effectHandle = ? WHERE behaviorID = ?");
    sqlite3_bind_int(stmt.get(), 1, effect_id);
    // An empty handle that was NULL stays NULL.
    auto bit = data.behaviors.find(behavior_id);
    const bool null_handle = effect_handle.empty() && bit != data.behaviors.end() && bit->second.effect_handle.empty() &&
                             bit->second.null_handle;
    if (!null_handle)
        sqlite3_bind_text(stmt.get(), 2, effect_handle.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 3, behavior_id);
    run(db.get(), stmt.get());

    // Update in-memory data
    if (bit != data.behaviors.end()) {
        bit->second.null_handle = null_handle;
        bit->second.effect_id = effect_id;
        bit->second.effect_handle = effect_handle;
    }
}

// ---------------------------------------------------------------------------
// Locale skill name loader
// ---------------------------------------------------------------------------

std::unordered_map<int, std::string> load_locale_skill_names(const std::string& locale_xml_path) {
    std::unordered_map<int, std::string> names;
    std::ifstream f(locale_xml_path);
    if (!f) return names;

    // Simple line-by-line parser — no XML library needed.
    // Looking for pairs:
    //   <phrase id="SkillBehavior_123_name">
    //     <translation locale="en_US">Some Name</translation>
    std::string line;
    int pending_skill_id = 0;
    while (std::getline(f, line)) {
        // Check for phrase id
        if (pending_skill_id == 0) {
            auto pos = line.find("SkillBehavior_");
            if (pos == std::string::npos) continue;
            auto id_start = pos + 14; // len("SkillBehavior_")
            auto id_end = line.find('_', id_start);
            if (id_end == std::string::npos) continue;
            // Check it's a _name phrase
            if (line.substr(id_end, 6) != "_name\"") continue;
            try {
                pending_skill_id = std::stoi(line.substr(id_start, id_end - id_start));
            } catch (...) { continue; }
        } else {
            // Look for en_US translation
            auto pos = line.find("locale=\"en_US\">");
            if (pos == std::string::npos) {
                // If we hit another phrase or closing tag, reset
                if (line.find("<phrase") != std::string::npos ||
                    line.find("</phrase>") != std::string::npos)
                    pending_skill_id = 0;
                continue;
            }
            auto text_start = pos + 15; // len("locale=\"en_US\">")
            auto text_end = line.find("</translation>", text_start);
            if (text_end != std::string::npos) {
                names[pending_skill_id] = line.substr(text_start, text_end - text_start);
            }
            pending_skill_id = 0;
        }
    }
    return names;
}

} // namespace skill_editor
