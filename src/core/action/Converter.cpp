#include "core/action/Converter.h"

#include "core/action/Action.h"
#include "core/action/ActionsManager.h"
#include "core/conflict/ConflictManager.h"
#include "core/git/commit.h"
#include "core/git/types.h"
#include "logging/Log.h"

#include <git2/commit.h>
#include <git2/message.h>
#include <git2/oid.h>
#include <git2/tree.h>
#include <git2/types.h>

#include <cassert>
#include <iomanip>
#include <optional>
#include <ostream>
#include <string>
#include <utility>

namespace core::action {

struct ActionInfo {
    std::string oid;
    std::string summary;
};

struct ConverterContext {
    git_repository* repo;
    std::string_view comment_str;

    git::tree_t root_tree;
    const core::rebase::StepResult* last_action = nullptr;
    git::commit_t base_commit;
    git_oid base_tree_id { };
};

bool set_base(ConverterContext& ctx, const git_oid& commit_id, const git_oid& tree_id) {
    git::commit_t commit;
    if (git_commit_lookup(&commit, ctx.repo, &commit_id) != 0) {
        return false;
    }

    ctx.base_commit  = std::move(commit);
    ctx.base_tree_id = tree_id;
    return true;
}

// Returns a commit whose tree is 'tree'. The current base is reused when its tree already matches,
// otherwise a parentless helper commit is created (only its tree matters).
const git_commit* ensure_base_commit(ConverterContext& ctx, const git_tree* tree, const git_commit* like) {
    const git_oid* tree_id = git_tree_id(tree);

    if (ctx.base_commit.get() != nullptr && git_oid_equal(&ctx.base_tree_id, tree_id) != 0) {
        return ctx.base_commit.get();
    }

    git_oid oid;
    const git_signature* author    = git_commit_author(like);
    const git_signature* committer = git_commit_committer(like);

    if (!git::create_commit(&oid, ctx.repo, author, committer, "rebase base", tree, nullptr, 0)) {
        return nullptr;
    }

    if (!set_base(ctx, oid, *tree_id)) {
        return nullptr;
    }

    return ctx.base_commit.get();
}

std::optional<std::string> normalize_message(const char* message) {
    git_buf buf = { };
    if (git_message_prettify(&buf, message != nullptr ? message : "", /*strip_comments=*/0, '#') != 0) {
        return std::nullopt;
    }

    std::string out(buf.ptr != nullptr ? buf.ptr : "", buf.size);
    git_buf_dispose(&buf);
    return out;
}

bool create_resolution_commit(
    ConverterContext& ctx,
    const git_commit* commit,
    const git_tree* prev_tree,
    const git_tree* resolution,
    const std::string& message,
    git_oid& out
) {
    const git_commit* parent = ensure_base_commit(ctx, prev_tree, commit);
    if (parent == nullptr) {
        return false;
    }

    const git_signature* author    = git_commit_author(commit);
    const git_signature* committer = git_commit_committer(commit);

    if (!git::create_commit(&out, ctx.repo, author, committer, message.c_str(), resolution, parent)) {
        return false;
    }

    return set_base(ctx, out, *git_tree_id(resolution));
}

bool create_reworded_commit(ConverterContext& ctx, const git_commit* commit, const std::string& message, git_oid& out) {
    git::tree_t tree;
    if (git_commit_tree(&tree, commit) != 0) {
        return false;
    }
    const std::size_t count = git_commit_parentcount(commit);

    std::vector<git::commit_t> parents_container { count };
    std::vector<const git_commit*> parents;
    parents.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
        if (git_commit_parent(&parents_container[i], commit, i) != 0) {
            return false;
        }

        parents.push_back(parents_container[i]);
    }

    return git::create_commit(
        &out,
        ctx.repo,
        git_commit_author(commit),
        git_commit_committer(commit),
        message.c_str(),
        tree,
        parents.data(),
        parents.size()
    );
}

std::optional<ActionInfo>
get_step_info(ConverterContext& ctx, const rebase::StepResult& step, conflict::ConflictManager& conflict_manager) {
    ActionInfo info;

    const Action& act  = *step.action;
    git_commit* commit = act.get_commit();

    const char* commit_summary = git_commit_summary(commit);
    const char* commit_message = git_commit_message(commit);

    info.summary = commit_summary != nullptr ? commit_summary : "";
    info.oid     = git_oid_tostr_s(git_commit_id(commit));

    std::optional<std::string> new_msg;
    if (act.has_msg()) {
        const auto msg = *act.get_msg();

        auto normalized = normalize_message(msg.c_str());
        if (!normalized.has_value()) {
            logging::Log::error("Could not normalize the commit message");
            return std::nullopt;
        }

        if (normalized->empty()) {
            logging::Log::error("Empty commit message");
            return std::nullopt;
        }

        auto original = normalize_message(commit_message);
        if (!original.has_value() || *normalized != *original) {
            new_msg = std::move(*normalized);
        }
    }

    const std::string message
        = new_msg.has_value() ? *new_msg : std::string { commit_message != nullptr ? commit_message : "" };

    const git_tree* prev_tree = (ctx.last_action == nullptr) ? ctx.root_tree.get() : ctx.last_action->tree.get();
    std::optional<git_oid> new_oid;

    if (prev_tree != nullptr && act.get_type() != ActionType::DROP) {
        git_tree* resolution = conflict_manager.get_trees_resolution(prev_tree, commit);

        if (resolution != nullptr) {
            git_oid oid;

            if (!create_resolution_commit(ctx, commit, prev_tree, resolution, message, oid)) {
                logging::Log::error("Failed to create commit for tree");
                return std::nullopt;
            }

            new_oid = oid;
        }
    }

    if (new_msg.has_value() && !new_oid.has_value()) {
        git_oid oid;

        if (!create_reworded_commit(ctx, commit, *new_msg, oid)) {
            logging::Log::error("Failed to create the reworded commit");
            return std::nullopt;
        }

        new_oid = oid;
    }

    if (new_oid.has_value()) {
        const git_oid* oid = &*new_oid;
        info.oid           = git_oid_tostr_s(oid);

        if (new_msg.has_value()) {
            git::commit_t created;
            if (git_commit_lookup(&created, ctx.repo, oid) != 0) {
                logging::Log::error("Failed to lookup the reworded commit");
            } else {
                const char* summary = git_commit_summary(created);
                if (summary != nullptr) {
                    info.summary = summary;
                }
            }
        }
    }

    return info;
}

void pick_to_todo(std::ostream& output, ActionInfo& info) {
    output << "pick " << info.oid << ' ' << info.summary << '\n';
}

void drop_to_todo(std::ostream& output, ActionInfo& info) {
    output << "drop " << info.oid << ' ' << info.summary << '\n';
}

void edit_to_todo(std::ostream& output, ActionInfo& info) {
    output << "edit " << info.oid << ' ' << info.summary << '\n';
}

void reword_to_todo(std::ostream& output, ActionInfo& info) { pick_to_todo(output, info); }

void squash_to_todo(std::ostream& output, ActionInfo& info) {
    output << "squash " << info.oid << ' ' << info.summary << '\n';
}

void fixup_to_todo(std::ostream& output, ActionInfo& info) {
    output << "fixup " << info.oid << ' ' << info.summary << '\n';
}

bool Converter::actions_to_todo(
    std::ostream& output,
    core::rebase::RebaseSession& session,
    const core::rebase::RebaseAnalysis& result,
    bool insert_break
) {
    ConverterContext ctx;

    auto& plan             = session.plan();
    const git_commit* root = plan.root_commit();

    assert(root != nullptr);
    ctx.repo        = git_commit_owner(root);
    ctx.comment_str = session.repo().comment_string();

    if (git_commit_tree(&ctx.root_tree, root) != 0) {
        logging::Log::error("Failed to read the tree of the root commit");
        return false;
    }

    if (!set_base(ctx, *git_commit_id(root), *git_tree_id(ctx.root_tree.get()))) {
        logging::Log::error("Failed to read the root commit");
        return false;
    }

    if (insert_break) {
        output << "break\n";
    }

    for (const auto& step : result.steps) {
        auto info = get_step_info(ctx, step, session.conflicts());

        if (!info.has_value()) {
            return false;
        }

        ctx.last_action = &step;

        switch (step.action->get_type()) {
        case ActionType::PICK:
            pick_to_todo(output, *info);
            break;

        case ActionType::DROP:
            drop_to_todo(output, *info);
            break;

        case ActionType::SQUASH:
            squash_to_todo(output, *info);
            break;

        case ActionType::FIXUP:
            fixup_to_todo(output, *info);
            break;

        case ActionType::REWORD:
            reword_to_todo(output, *info);
            break;

        case ActionType::EDIT:
            edit_to_todo(output, *info);
            break;
        }
    }

    return true;
}

}
