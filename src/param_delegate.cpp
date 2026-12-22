#include "param_delegate.h"

#include <QComboBox>
#include <QLineEdit>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <QCompleter>
#include <QSortFilterProxyModel>
#include <QStandardItemModel>

#include <algorithm>

namespace skill_editor {

// What a cell holds. For a parameter that is not set, its text ends in the game's default,
// as in "— (45)"; the editor starts there.
struct Stored {
    bool set = false;
    double value = 0.0;
};
static Stored stored_value(const QModelIndex& index) {
    Stored s;
    const QString text = index.data().toString();
    s.value = text.toDouble(&s.set);
    if (!s.set) s.value = text.section('(', 1).chopped(text.endsWith(')') ? 1 : 0).toDouble();
    return s;
}

static double editor_value(const QWidget* editor) {
    if (auto* combo = qobject_cast<const QComboBox*>(editor)) return combo->currentData().toDouble();
    if (auto* spin = qobject_cast<const QSpinBox*>(editor)) return spin->value();
    if (auto* spin = qobject_cast<const QDoubleSpinBox*>(editor)) return spin->value();
    return 0.0;
}

// Notes on the editor when the user types into it.
static void mark_typing(QAbstractSpinBox* spin) {
    if (auto* line = spin->findChild<QLineEdit*>())
        QObject::connect(line, &QLineEdit::textEdited, spin, [spin] { spin->setProperty("touched", true); });
}

ParamDelegate::ParamDelegate(const CdClientData* data, QObject* parent)
    : QStyledItemDelegate(parent), data_(data) {}

QString ParamDelegate::param_type(const QModelIndex& index) const {
    // Type is in column 2 of the same row
    auto type_idx = index.sibling(index.row(), 2);
    return type_idx.data().toString();
}

QWidget* ParamDelegate::createEditor(QWidget* parent,
                                      const QStyleOptionViewItem& option,
                                      const QModelIndex& index) const {
    // Only edit column 1 (value)
    if (index.column() != 1)
        return QStyledItemDelegate::createEditor(parent, option, index);

    const QString type = param_type(index);
    const auto [has_value, stored] = stored_value(index);
    const bool whole = stored == static_cast<int>(stored);

    if (type == "bool") {
        auto* combo = new QComboBox(parent);
        combo->addItem("0  (false)", 0.0);
        combo->addItem("1  (true)", 1.0);
        // The game treats anything but 0 as true; keep an odd value until it is changed.
        if (has_value && stored != 0.0 && stored != 1.0)
            combo->addItem(index.data().toString() + "  (true, as stored)", stored);
        connect(combo, &QComboBox::activated, combo, [combo] { combo->setProperty("touched", true); });
        return combo;
    }

    if ((type == "behavior" || type == "int") && whole) {
        auto* spin = new QSpinBox(parent);
        spin->setRange(type == "int" ? -999999 : -1, 999999);
        mark_typing(spin);
        return spin;
    }

    // float, or a fraction stored where a whole number is expected
    auto* spin = new QDoubleSpinBox(parent);
    spin->setRange(-999999.0, 999999.0);
    spin->setDecimals(4);
    mark_typing(spin);
    return spin;
}

void ParamDelegate::setEditorData(QWidget* editor, const QModelIndex& index) const {
    const double stored = stored_value(index).value;
    if (auto* combo = qobject_cast<QComboBox*>(editor)) {
        combo->setCurrentIndex(std::max(0, combo->findData(stored)));
    } else if (auto* spin = qobject_cast<QSpinBox*>(editor)) {
        spin->setValue(static_cast<int>(stored));
    } else if (auto* dspin = qobject_cast<QDoubleSpinBox*>(editor)) {
        dspin->setValue(stored);
    }
    editor->setProperty("start", editor_value(editor));
}

void ParamDelegate::setModelData(QWidget* editor, QAbstractItemModel* model,
                                  const QModelIndex& index) const {
    if (auto* spin = qobject_cast<QAbstractSpinBox*>(editor)) spin->interpretText();
    const double value = editor_value(editor);
    const bool touched = editor->property("touched").toBool();  // typed or picked, even the same value

    // Opening a cell and leaving it must not write anything. Compared with what the editor
    // started at, because that can be less exact than what is stored.
    const Stored stored = stored_value(index);
    if (!touched && value == editor->property("start").toDouble()) return;
    if (stored.set && value == stored.value) return;

    if (value == static_cast<int>(value))
        model->setData(index, QString::number(static_cast<int>(value)));
    else
        model->setData(index, QString::number(value, 'f', 4));
}

} // namespace skill_editor
