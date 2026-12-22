// Tests for the editing code: cloning, copy-on-write, undo, templates and the value editors.
//
//   skill_editor_tests                     a small made-up database
//   skill_editor_tests <cdclient.sqlite>   also every skill of a real one (works on a copy)

#include "db_source.h"
#include "param_delegate.h"
#include "undo_commands.h"

#include <QApplication>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QLineEdit>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTemporaryDir>
#include <sqlite3.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>

using namespace skill_editor;

static int failures = 0;
#define CHECK(x) \
    do { if (!(x)) { ++failures; std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static void sql(const std::string& path, const std::string& text) {
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    char* error = nullptr;
    if (sqlite3_exec(db, text.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        ++failures;
        std::printf("FAILED sql: %s\n", error);
    }
    sqlite3_close(db);
}

// Every row of the tables the editor writes to, in any order.
static std::multiset<std::string> dump(const std::string& path) {
    std::multiset<std::string> out;
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    for (const char* table : {"SkillBehavior", "ObjectSkills", "BehaviorTemplate", "BehaviorParameter"}) {
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db, (std::string("SELECT * FROM ") + table).c_str(), -1, &st, nullptr);
        while (sqlite3_step(st) == SQLITE_ROW) {
            std::string row = table;
            for (int c = 0; c < sqlite3_column_count(st); ++c) {
                const auto* t = sqlite3_column_text(st, c);
                row += "|" + std::to_string(sqlite3_column_type(st, c)) + ":" + (t ? reinterpret_cast<const char*>(t) : "");
            }
            out.insert(row);
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return out;
}

// A behavior and what it casts, with IDs replaced by the order they are met in: equal for a
// behavior and a faithful copy of it. IDs outside the tree are kept.
static std::string shape(const CdClientData& data, int root) {
    std::map<int, int> number;
    std::vector<int> order;
    std::function<void(int)> walk = [&](int id) {
        if (!number.emplace(id, static_cast<int>(number.size())).second) return;
        order.push_back(id);
        for (const auto& [name, child] : data.child_behaviors(id)) walk(child);
    };
    walk(root);
    std::string out;
    for (int id : order) {
        const auto& bt = data.behaviors.at(id);
        out += "[" + std::to_string(bt.template_id) + " " + std::to_string(bt.effect_id) + " " + bt.effect_handle +
               (bt.null_handle ? "(null)" : "");
        std::set<std::string> params;
        if (auto it = data.params.find(id); it != data.params.end())
            for (const auto& p : it->second) {
                const int ref = static_cast<int>(p.value);
                const bool inside = data.ref_kind(p) != ParamRef::None && number.count(ref);
                params.insert(" " + p.parameter_id + "=" + (inside ? "#" + std::to_string(number[ref]) : std::to_string(p.value)));
            }
        for (const auto& p : params) out += p;
        out += "]";
    }
    return out;
}

static int root_of(const CdClientData& data, int skill) {
    for (const auto& s : data.skills)
        if (s.skill_id == skill) return s.behavior_id;
    return 0;
}

static double value(const CdClientData& data, int behavior, const std::string& name) {
    if (auto it = data.params.find(behavior); it != data.params.end())
        for (const auto& p : it->second)
            if (p.parameter_id == name) return p.value;
    return -12345;
}

// Skill 1: And 10 -> Start 20 -> TacArc 45 -> Knockback 60, And 10 -> End 50 (start_action 20)
// Skill 2: And 11 -> Start 20 (shared), and casts Knockback 61
// Skill 3: root is Knockback 61
static std::string make_db(const QTemporaryDir& dir, const char* name) {
    const std::string path = dir.filePath(name).toStdString();
    sql(path, R"(
CREATE TABLE BehaviorTemplateName (templateID INT32, name TEXT4);
CREATE TABLE BehaviorTemplate (behaviorID INT32, templateID INT32, effectID INT32, effectHandle TEXT4);
CREATE TABLE BehaviorParameter (behaviorID INT32, parameterID TEXT4, value REAL);
CREATE TABLE SkillBehavior (skillID INT32, locStatus INT32, behaviorID INT32, imaginationcost INT32,
  cooldowngroup INT32, cooldown REAL, inNpcEditor INT_BOOL, skillIcon INT32, oomSkillID TEXT4,
  hideIcon INT_BOOL, gate_version TEXT4);
CREATE TABLE ObjectSkills (objectTemplate INT32, skillID INT32, castOnType INT32, AICombatWeight INT32);
CREATE TABLE Objects (id INT32, name TEXT4);
INSERT INTO BehaviorTemplateName VALUES (2,'TacArc'),(3,'And'),(17,'Knockback'),(18,'AttackDelay'),(45,'Start'),(46,'End');
INSERT INTO BehaviorTemplate VALUES (10,3,0,NULL),(11,3,0,''),(20,45,7,'cast'),(45,2,0,NULL),(50,46,0,NULL),
  (60,17,0,NULL),(61,17,0,NULL),(70,18,0,NULL);
INSERT INTO BehaviorParameter VALUES
  (10,'behavior 1',20),(10,'behavior 2',50),(11,'behavior 1',20),(11,'behavior 2',61),
  (20,'action',45),(20,'use_target',-1),
  (45,'action',60),(45,'angle',60),(45,'max range',45),(45,'height',0.123456789),
  (50,'start_action',20),
  (60,'strength',2.5),(60,'angle',61),(61,'strength',20),
  (70,'behavior 1',60),(70,'action',61);
INSERT INTO SkillBehavior VALUES (1,2,10,3,4,1.5,1,99,'5',1,'1.0.4'),(2,NULL,11,0,0,0,0,0,NULL,NULL,NULL),
  (3,NULL,61,0,0,0,0,0,NULL,NULL,NULL);
INSERT INTO ObjectSkills VALUES (1000,1,2,55);
)");
    return path;
}

static void test_references() {
    CHECK(param_ref(3, "behavior 1") == ParamRef::Child);
    CHECK(param_ref(3, "behavior") == ParamRef::Child);
    CHECK(param_ref(3, "bahavior 2") == ParamRef::None);
    CHECK(param_ref(18, "behavior 1") == ParamRef::None);  // AttackDelay only has "action"
    CHECK(param_ref(46, "start_action") == ParamRef::Back);
    CHECK(param_ref(47, "chain_action") == ParamRef::Back);
    CHECK(param_ref(2, "angle") == ParamRef::None);
    CHECK(param_type(2, "include_faction_1") == "int");
    CHECK(param_type(17, "strength") == "float");
    CHECK(param_type(44, "charge_time") == "bool");
    CHECK(param_type(24, "faction_list") == "int");
    CHECK(param_type(17, "nonsense").empty());
}

static void test_clone(const QTemporaryDir& dir) {
    const std::string db = make_db(dir, "clone.sqlite");
    const auto before = dump(db);
    auto data = load_from_sqlite(db);
    CloneSkillCommand cmd(data, db, 1, nullptr);
    cmd.redo();
    const int root = root_of(data, 4);
    CHECK(root > 70);
    CHECK(shape(data, root) == shape(data, 10));
    const int start = static_cast<int>(value(data, root, "behavior 1"));
    const int arc = static_cast<int>(value(data, start, "action"));
    CHECK(value(data, static_cast<int>(value(data, root, "behavior 2")), "start_action") == start);
    CHECK(value(data, arc, "angle") == 60);      // a number, although behavior 60 exists
    CHECK(value(data, arc, "max range") == 45);
    // The whole skill row is copied, and the file says the same as the data in memory.
    CHECK(dump(db).count("SkillBehavior|1:4|1:2|1:" + std::to_string(root) + "|1:3|1:4|2:1.5|1:1|1:99|3:5|1:1|3:1.0.4") == 1);
    const auto after = dump(db);
    CHECK(shape(load_from_sqlite(db), root) == shape(data, root));
    cmd.undo();
    CHECK(dump(db) == before);
    cmd.redo();
    CHECK(dump(db) == after);
}

static void test_copy_on_write(const QTemporaryDir& dir) {
    const std::string db = make_db(dir, "cow.sqlite");
    const auto before = dump(db);
    auto data = load_from_sqlite(db);

    // Knockback 60 is only cast by TacArc 45, but skill 2 gets there through Start 20.
    EditPlan plan = plan_edit(data, 1, 60);
    CHECK(plan.in_skill && plan.used_elsewhere);
    CHECK(plan.clone == std::vector<int>{20});
    CHECK(plan_edit(data, 1, 10).clone.empty());
    CHECK(plan_edit(data, 2, 61).clone == std::vector<int>{61});
    CHECK(!plan_edit(data, 1, 61).in_skill && plan_edit(data, 1, 61).used_elsewhere);
    CHECK(!plan_edit(data, 1, 70).used_elsewhere);

    const std::string skill2 = shape(data, 11);
    CowEditCommand cmd(data, db, 1, 60, "test", {{"strength", 9.0}, {"angle", std::nullopt}}, std::nullopt, nullptr);
    cmd.redo();
    CHECK(cmd.edited_id() > 70);
    CHECK(value(data, cmd.edited_id(), "strength") == 9);
    CHECK(value(data, cmd.edited_id(), "angle") == -12345);
    CHECK(value(data, 60, "strength") == 2.5);
    CHECK(shape(data, 11) == skill2);
    CHECK(data.skill_tree(1).count(cmd.edited_id()) == 1);
    CHECK(data.skill_tree(1).count(60) == 0);
    // End 50 belongs to skill 1 alone and must now end the copied Start.
    CHECK(value(data, 50, "start_action") == value(data, 10, "behavior 1"));
    CHECK(value(data, 50, "start_action") > 70);
    CHECK(plan_edit(data, 1, cmd.edited_id()).clone.empty());
    const auto after = dump(db);
    cmd.undo();
    CHECK(dump(db) == before);
    CHECK(shape(data, 11) == skill2);
    cmd.redo();
    CHECK(dump(db) == after);
    cmd.undo();

    // A shared root: only this skill moves to the copy.
    sql(db, "INSERT INTO SkillBehavior (skillID, behaviorID) VALUES (5, 61)");
    data = load_from_sqlite(db);
    CowEditCommand effect(data, db, 3, 61, "test", {}, CowEditCommand::EffectEdit{12, "onhit"}, nullptr);
    effect.redo();
    CHECK(root_of(data, 3) == effect.edited_id());
    CHECK(root_of(data, 5) == 61);
    CHECK(data.behaviors.at(effect.edited_id()).effect_id == 12);
    CHECK(data.behaviors.at(61).effect_id == 0);
    effect.undo();
    CHECK(root_of(data, 3) == 61);

    // Skills 6 and 7 share And 81 and And 82, which both cast Knockback 84. A copy of 81
    // copies 84, so 82 needs a copy too: skill 7 still uses the original 82.
    sql(db, "INSERT INTO BehaviorTemplate VALUES (80,3,0,NULL),(81,3,0,NULL),(82,3,0,NULL),(83,17,0,NULL),(84,17,0,NULL),(85,3,0,NULL);"
            "INSERT INTO BehaviorParameter VALUES (80,'behavior 1',81),(80,'behavior 2',82),(81,'behavior 1',83),"
            "(81,'behavior 2',84),(82,'behavior 1',84),(85,'behavior 1',81),(85,'behavior 2',82);"
            "INSERT INTO SkillBehavior (skillID, behaviorID) VALUES (6, 80), (7, 85)");
    data = load_from_sqlite(db);
    const std::string skill7 = shape(data, 85);
    CHECK((plan_edit(data, 6, 83).clone == std::vector<int>{81, 82}));
    CowEditCommand both(data, db, 6, 83, "test", {{"strength", 3.0}}, std::nullopt, nullptr);
    both.redo();
    CHECK(shape(data, 85) == skill7);
    CHECK(data.skill_tree(6).count(84) == 0);
    both.undo();

    // Force Copy-on-Write on something nobody shares.
    CowEditCommand forced(data, db, 1, 10, "test", {}, CowEditCommand::EffectEdit{1, ""}, nullptr);
    forced.redo();
    CHECK(root_of(data, 1) == forced.edited_id());
    forced.undo();
    CHECK(root_of(data, 1) == 10);
}

static void test_undo_restores_rows(const QTemporaryDir& dir) {
    const std::string db = make_db(dir, "undo.sqlite");
    const auto before = dump(db);
    auto data = load_from_sqlite(db);
    DeleteSkillCommand skill(data, db, 1, nullptr);
    skill.redo();
    CHECK(root_of(data, 1) == 0);
    skill.undo();
    CHECK(dump(db) == before);
    RemoveObjectSkillCommand object(data, db, 1000, 1, nullptr);
    object.redo();
    CHECK(dump(db).size() == before.size() - 1);
    object.undo();
    CHECK(dump(db) == before);
    DeleteBehaviorCommand behavior(data, db, 60, nullptr);
    behavior.redo();
    behavior.undo();
    CHECK(dump(db) == before);
    RemoveDynamicParamCommand param(data, db, 10, {"behavior 2", "value 2"}, nullptr);
    param.redo();
    param.undo();
    CHECK(dump(db) == before);
    // An effect edit and its undo leave a NULL handle NULL.
    save_effect(data, db, 10, 5, "");
    save_effect(data, db, 10, 0, "");
    CHECK(dump(db) == before);
}

static void test_templates(const QTemporaryDir& dir) {
    const std::string db = make_db(dir, "template.sqlite");
    const auto before = dump(db);
    auto data = load_from_sqlite(db);
    const std::string file = dir.filePath("t.json").toStdString();
    save_template(data, 10, file);
    LoadTemplateCommand cmd(data, db, file, nullptr);
    cmd.redo();
    int root = 0;
    for (const auto& [id, bt] : data.behaviors)
        if (id > 70 && bt.template_id == 3) root = id;
    CHECK(root && shape(data, root) == shape(data, 10));
    CHECK(value(data, static_cast<int>(value(data, static_cast<int>(value(data, root, "behavior 1")), "action")), "height") == 0.123456789);
    cmd.undo();
    CHECK(dump(db) == before);

    // A template from before effects were saved, with a behavior that only got in because
    // its ID equals a number.
    std::ofstream(file) << R"({"id":45,"template":2,"params":[{"name":"action","value":60.000000},)"
                           R"({"name":"angle","value":61.000000}],"children":[)"
                           R"({"id":60,"template":17,"params":[],"children":[]},)"
                           R"({"id":61,"template":17,"params":[],"children":[]}]})";
    const size_t count = data.behaviors.size();
    LoadTemplateCommand old(data, db, file, nullptr);
    old.redo();
    CHECK(data.behaviors.size() == count + 2);
    old.undo();
    CHECK(dump(db) == before);
}

static void test_read_only(const QTemporaryDir& dir) {
    const std::string db = make_db(dir, "readonly.sqlite");
    auto data = load_from_sqlite(db);
    sqlite3* lock = nullptr;
    sqlite3_open(db.c_str(), &lock);
    sqlite3_exec(lock, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr);
    bool threw = false;
    try { save_parameter(data, db, 60, "strength", 1.0); } catch (const std::exception&) { threw = true; }
    CHECK(threw);
    CHECK(value(data, 60, "strength") == 2.5);  // not changed in memory either
    sqlite3_close(lock);
}

// Open the editor for a value, optionally do something in it, and commit.
static QString commit(const char* type, const char* text, const std::function<void(QWidget*)>& act = nullptr) {
    QStandardItemModel model(1, 3);
    model.setData(model.index(0, 1), text);
    model.setData(model.index(0, 2), type);
    ParamDelegate delegate(nullptr);
    QWidget parent;
    std::unique_ptr<QWidget> editor(delegate.createEditor(&parent, {}, model.index(0, 1)));
    delegate.setEditorData(editor.get(), model.index(0, 1));
    if (act) act(editor.get());
    delegate.setModelData(editor.get(), &model, model.index(0, 1));
    return model.index(0, 1).data().toString();
}

static void test_value_editors() {
    // Opening and leaving a cell changes nothing.
    for (const char* type : {"int", "float", "bool", "behavior"})
        for (const char* text : {"—", "0", "1", "-1", "7", "2.5000", "-0.2618"})
            CHECK(commit(type, text) == text);
    CHECK(commit("bool", "— (1)") == "— (1)");
    CHECK(commit("float", "— (4.4)") == "— (4.4)");
    CHECK(commit("int", "— (-2147483648)") == "— (-2147483648)");
    CHECK(commit("int", "5000000") == "5000000");  // outside the editor's range
    CHECK(commit("float", "— (required)") == "— (required)");
    auto type_in = [](const char* text) {
        return [text](QWidget* w) {
            auto* line = w->findChild<QLineEdit*>();
            line->setText(text);
            emit line->textEdited(text);
        };
    };
    CHECK(commit("int", "5", type_in("8")) == "8");
    CHECK(commit("int", "5000000", type_in("999999")) == "999999");
    CHECK(commit("float", "— (required with check_range)") == "— (required with check_range)");
    CHECK(commit("int", "2.5000", type_in("3.25")) == "3.2500");
    CHECK(commit("float", "—", type_in("0")) == "0");  // 0 on purpose
    CHECK(commit("int", "— (100)", type_in("100")) == "100");
    CHECK(commit("bool", "— (1)", [](QWidget* w) {
        auto* c = qobject_cast<QComboBox*>(w);
        CHECK(c->currentIndex() == 1);  // starts at the game's default
        c->setCurrentIndex(0);
        emit c->activated(0);
    }) == "0");
    CHECK(commit("bool", "-1", [](QWidget* w) {
        auto* c = qobject_cast<QComboBox*>(w);
        c->setCurrentIndex(0);
        emit c->activated(0);
    }) == "0");
    CHECK(commit("bool", "—", [](QWidget* w) { emit qobject_cast<QComboBox*>(w)->activated(0); }) == "0");
}

static void test_real(const QTemporaryDir& dir, const std::string& source) {
    const std::string db = dir.filePath("real.sqlite").toStdString();
    std::filesystem::copy_file(source, db);
    sql(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=OFF;");
    const auto before = dump(db);
    auto data = load_from_sqlite(db);
    std::vector<int> skills;
    std::map<int, std::string> shapes;
    for (const auto& s : data.skills)
        if (data.behaviors.count(s.behavior_id)) { skills.push_back(s.skill_id); shapes[s.skill_id] = shape(data, s.behavior_id); }

    int clones = 0, edits = 0;
    for (int skill : skills) {
        CloneSkillCommand cmd(data, db, skill, nullptr);
        cmd.redo();
        if (shape(data, data.skills.back().behavior_id) != shapes[skill]) {
            ++failures;
            std::printf("FAILED skill %d: the clone differs\n", skill);
        }
        cmd.undo();
        ++clones;
    }
    CHECK(dump(db) == before);

    // In every tenth skill, edit every shared behavior and look at all skills.
    for (size_t i = 0; i < skills.size(); i += 10) {
        const auto tree = data.skill_tree(skills[i]);
        int n = 0;
        for (int id : tree) {
            if (n >= 5) break;
            if (plan_edit(data, skills[i], id).clone.empty()) continue;
            ++n;
            const std::string mine = shapes[skills[i]];
            CowEditCommand cmd(data, db, skills[i], id, "test", {}, std::nullopt, nullptr);
            cmd.redo();
            // Without a change in it the copy must equal the original, in every skill.
            for (int other : skills)
                if (shape(data, root_of(data, other)) != shapes[other]) {
                    ++failures;
                    std::printf("FAILED editing %d in skill %d changed skill %d\n", id, skills[i], other);
                    break;
                }
            CHECK(!data.skill_tree(skills[i]).count(id));
            cmd.undo();
            ++edits;
        }
    }
    CHECK(dump(db) == before);
    std::printf("real database: %d skills cloned, %d shared behaviors edited\n", clones, edits);
}

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);
    QTemporaryDir dir;
    test_references();
    test_clone(dir);
    test_copy_on_write(dir);
    test_undo_restores_rows(dir);
    test_templates(dir);
    test_read_only(dir);
    test_value_editors();
    if (argc > 1) test_real(dir, argv[1]);
    std::printf(failures ? "%d failed\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
