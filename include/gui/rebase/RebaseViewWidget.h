#pragma once

#include "app/conflict/ConflictCheckout.h"
#include "app/conflict/ConflictEditorManager.h"
#include "app/rebase/RebaseController.h"
#include "core/action/Action.h"
#include "core/git/GitGraph.h"
#include "core/rebase/RebaseAnalysis.h"
#include "gui/git/CommitViewWidget.h"
#include "gui/git/ConflictWidget.h"
#include "gui/git/DiffWidget.h"
#include "gui/git/Graph.h"
#include "gui/git/GraphPresenter.h"
#include "gui/rebase/RebaseActionDelegate.h"

#include <git2/oid.h>
#include <git2/types.h>

#include <QBoxLayout>
#include <QGridLayout>
#include <QLabel>
#include <QListWidgetItem>
#include <QObject>
#include <QPushButton>
#include <QSplitter>
#include <QStackedLayout>
#include <QWidget>

namespace gui::rebase {

class RebaseViewWidget : public QWidget {
    Q_OBJECT
public:
    using GitGraph = core::git::GitGraph<void>;

    RebaseViewWidget(QWidget* parent = nullptr);

    void setSession(app::rebase::RebaseController* controller, GitGraph&& graph);

    void hideOldCommits() const { m_graphs.old->hide(); }

    void hideResultCommits() const { m_graphs.result->hide(); }

    void showResultCommits() const { m_graphs.result->show(); }

    void showOldCommits() const { m_graphs.old->show(); }

    QListView* getList() { return m_list; }

    void moveActionDown() { moveSelectedAction(true); }

    void moveActionUp() { moveSelectedAction(false); }

    void moveSelectedAction(bool down);

    void changeActionType();
    void changeActionType(core::action::ActionType type);

    core::rebase::RebaseAnalysisPtr rebaseAnalysis() const { return m_controller->analysis(); }

signals:
    void currentStepChanged(core::rebase::RebaseAnalysisConstPtr analysis, int row);

private:
    QPersistentModelIndex m_current;

    core::rebase::StepConflict* m_current_conflict = nullptr;
    app::rebase::RebaseController* m_controller    = nullptr;

    app::conflict::ConflictEditorManager* m_conflict_editor_manager = nullptr;

    QListView* m_list;
    rebase::RebaseActionDelegate* m_action_delegate;

    struct {
        git::GraphPresenter* presenter;
        git::GraphWidget* old;
        git::GraphWidget* result;
    } m_graphs;

    git::CommitViewWidget* m_commit_view;
    git::DiffWidget* m_diff_widget;
    git::ConflictWidget* m_conflict_widget;

    GitGraph m_graph;

    void initializeGraph();

    void changedListSelection(const QModelIndex& index);
    void publishCurrentStep();
    void updateConflict(int row);
    void syncConflictEditors();
    void updateConflicts();

    void openConflictEditor(
        std::size_t id,
        const QString& path,
        const core::conflict::ConflictEntry& entry,
        git::ConflictWidget::ConflictEditMode mode
    );

    void editConflictResolution(app::conflict::ConflictFileId id, app::conflict::FileState type);
    void showConflictEditorError(app::conflict::ConflictFileId id, QString message);

    void resolutionStart();
    void resolutionCancel(bool ask);
    void resolutionSave();
};
}
