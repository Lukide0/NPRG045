#include "core/git/diff.h"

#include "core/action/Action.h"
#include "core/conflict/ConflictManager.h"
#include "core/git/types.h"
#include "core/rebase/RebaseAnalysis.h"
#include "utils/unexpected.h"

#include <cassert>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <git2/buffer.h>
#include <git2/commit.h>
#include <git2/diff.h>
#include <git2/index.h>
#include <git2/merge.h>
#include <git2/patch.h>
#include <git2/tree.h>
#include <git2/types.h>

namespace core::git {

// NOTE: This callback is called once per file
int diff_file_callback(const git_diff_delta* delta, float /*unused*/, void* state_raw);

// NOTE: This callback is called once per hunk
int diff_hunk_callback(const git_diff_delta* delta, const git_diff_hunk* hunk, void* state_raw);

// NOTE: This callback is called once per line
int diff_line_callback(
    const git_diff_delta* delta, const git_diff_hunk* hunk, const git_diff_line* line, void* state_raw
);

class diff_state_t {
public:
    std::vector<diff_files_t> files;

    diff_files_t& add_file(const git_diff_file& old_file, const git_diff_file& new_file) {
        return create_file(old_file, new_file);
    }

    diff_hunk_t& add_hunk() {
        auto& file = get_file();
        file.hunks.emplace_back();

        return file.hunks.back();
    }

    diff_files_t& get_file() { return files.back(); }

    diff_hunk_t& get_hunk() { return get_file().hunks.back(); }

private:
    static diff_file_t create_file(const git_diff_file& file) {
        return {
            .mode = file.mode,
            .path = file.path,
            .id   = file.id,
        };
    }

    diff_files_t& create_file(const git_diff_file& old_file, const git_diff_file& new_file) {
        files.push_back(
            {
                .new_file   = create_file(new_file),
                .old_file   = create_file(old_file),
                .state      = diff_files_t::State::UNMODIFIED,
                .similarity = 0,
                .hunks      = { },
            }
        );

        return files.back();
    }
};

diff_result_t prepare_resolution_diff(
    git_tree* old_tree, git_commit* new_commit, conflict::ConflictManager& conflicts, const git_diff_options* opts
) {
    git_repository* repo = nullptr;
    if (old_tree != nullptr) {
        repo = git_tree_owner(old_tree);
    }

    if (repo == nullptr && new_commit != nullptr) {
        repo = git_commit_owner(new_commit);
    }

    if (repo == nullptr) {
        return { .state = diff_result_t::State::FAILED_TO_CREATE_DIFF, .diff = { } };
    }

    if (new_commit == nullptr) {
        return prepare_diff(old_tree, nullptr, repo, opts);
    }

    tree_t new_tree;
    if (git_commit_tree(&new_tree, new_commit) != 0) {
        diff_result_t res;
        res.state = diff_result_t::FAILED_TO_RETRIEVE_TREE;
        return res;
    }

    git_tree* resolution_tree = conflicts.get_trees_resolution(old_tree, new_commit);

    if (resolution_tree == nullptr) {
        return prepare_diff(old_tree, new_tree, repo, opts);
    }

    return prepare_diff(old_tree, resolution_tree, repo, opts);
}

diff_result_t prepare_resolution_diff(
    const git_oid* old_tree,
    const rebase::StepResult& new_tree,
    conflict::ConflictManager& conflicts,
    const git_diff_options* opts
) {
    assert(new_tree.action != nullptr);

    git_commit* commit   = new_tree.action->get_commit();
    git_repository* repo = git_commit_owner(commit);

    tree_t tree;
    if (git_tree_lookup(&tree, repo, old_tree) != 0) {
        diff_result_t res;
        res.state = diff_result_t::FAILED_TO_RETRIEVE_TREE;
        return res;
    }

    return prepare_resolution_diff(tree, new_tree, conflicts, opts);
}

diff_result_t prepare_resolution_diff(
    git_tree* old_tree,
    const rebase::StepResult& new_tree,
    conflict::ConflictManager& conflicts,
    const git_diff_options* opts
) {
    git_repository* repo = nullptr;
    if (old_tree != nullptr) {
        repo = git_tree_owner(old_tree);
    }

    git_commit* commit = new_tree.action->get_commit();

    if (repo == nullptr) {
        repo = git_commit_owner(commit);
    }

    git_tree* resolution_tree = conflicts.get_trees_resolution(old_tree, commit);
    if (resolution_tree == nullptr) {
        return prepare_diff(old_tree, new_tree.tree.get(), repo, opts);
    }

    return prepare_diff(old_tree, resolution_tree, repo, opts);
}

diff_result_t prepare_diff(git_tree* old_tree, git_tree* new_tree, git_repository* repo, const git_diff_options* opts) {
    diff_result_t res;

    if (git_diff_tree_to_tree(&res.diff, repo, old_tree, new_tree, opts) != 0) {
        res.state = diff_result_t::FAILED_TO_CREATE_DIFF;
    }

    return res;
}

diff_result_t prepare_diff(git_commit* old_commit, git_commit* new_commit, const git_diff_options* opts) {
    tree_t old_tree;
    tree_t new_tree;

    diff_result_t res;
    git_repository* repo = nullptr;

    if (old_commit != nullptr) {
        if (git_commit_tree(&old_tree, old_commit) != 0) {
            res.state = diff_result_t::FAILED_TO_RETRIEVE_TREE;
            return res;
        } else {
            repo = git_tree_owner(old_tree);
        }
    }

    if (new_commit != nullptr) {
        if (git_commit_tree(&new_tree, new_commit) != 0) {
            res.state = diff_result_t::FAILED_TO_RETRIEVE_TREE;
            return res;
        } else if (repo == nullptr) {
            repo = git_tree_owner(new_tree);
        }
    }

    if (res.state != diff_result_t::OK) {
        return res;
    }

    return prepare_diff(old_tree, new_tree, repo, opts);
}

std::vector<diff_files_t> create_diff(git_diff* diff) {
    git_diff_find_similar(diff, nullptr);

    diff_state_t state;

    git_diff_foreach(diff, diff_file_callback, nullptr, diff_hunk_callback, diff_line_callback, &state);

    return state.files;
}

int diff_file_callback(const git_diff_delta* delta, float /*unused*/, void* state_raw) {
    auto* state = reinterpret_cast<diff_state_t*>(state_raw);

    diff_files_t& file = state->add_file(delta->old_file, delta->new_file);
    switch (delta->status) {
    case GIT_DELTA_UNMODIFIED:
        file.state = diff_files_t::State::UNMODIFIED;
        break;
    case GIT_DELTA_ADDED:
        file.state = diff_files_t::State::ADDED;
        break;
    case GIT_DELTA_DELETED:
        file.state = diff_files_t::State::DELETED;
        break;
    case GIT_DELTA_MODIFIED:
        file.state = diff_files_t::State::MODIFIED;
        break;
    case GIT_DELTA_RENAMED:
        file.state      = diff_files_t::State::MOVED;
        file.similarity = delta->similarity;
        break;
    case GIT_DELTA_COPIED:
        file.state      = diff_files_t::State::COPIED;
        file.similarity = delta->similarity;
        break;
    case GIT_DELTA_IGNORED:
        file.state = diff_files_t::State::IGNORED;
        break;
    case GIT_DELTA_UNTRACKED:
        file.state = diff_files_t::State::UNTRACKED;
        break;
    case GIT_DELTA_TYPECHANGE:
        file.state = diff_files_t::State::TYPECHANGE;
        break;
    case GIT_DELTA_UNREADABLE:
        file.state = diff_files_t::State::UNREADABLE;
        break;
    case GIT_DELTA_CONFLICTED:
        file.state = diff_files_t::State::CONFLICTED;
        break;
    }

    return 0;
}

int diff_hunk_callback(const git_diff_delta* /*unused*/, const git_diff_hunk* hunk, void* state_raw) {

    auto* state            = reinterpret_cast<diff_state_t*>(state_raw);
    diff_hunk_t& file_hunk = state->add_hunk();

    std::string_view str(hunk->header, hunk->header_len);
    // "@@ ... @@ ..."
    str = str.substr(2);
    // " ... @@ ..."
    str = str.substr(str.find_first_of('@'));
    // "@@ ...
    str = str.substr(3);

    if (str.ends_with('\r')) {
        str = str.substr(0, str.size() - 1);
    }

    if (str.ends_with('\n')) {
        str = str.substr(0, str.size() - 1);
    }

    file_hunk.header_context = str;
    file_hunk.new_file       = {
        .offset = hunk->new_start,
        .count  = hunk->new_lines,
    };

    file_hunk.old_file = {
        .offset = hunk->old_start,
        .count  = hunk->old_lines,
    };

    return 0;
}

int diff_line_callback(
    const git_diff_delta* /*unused*/, const git_diff_hunk* /*unused*/, const git_diff_line* line, void* state_raw
) {

    auto* state            = reinterpret_cast<diff_state_t*>(state_raw);
    diff_hunk_t& file_hunk = state->get_hunk();

    auto origin = static_cast<git_diff_line_t>(line->origin);

    diff_line_t diff;
    diff.new_lineno = line->new_lineno;
    diff.old_lineno = line->old_lineno;

    std::string_view line_content(line->content, line->content_len);

    if (line_content.ends_with('\r')) {
        line_content = line_content.substr(0, line_content.size() - 1);
    }

    if (line_content.ends_with('\n')) {
        line_content = line_content.substr(0, line_content.size() - 1);
    }

    diff.content = line_content;

    switch (origin) {
    case GIT_DIFF_LINE_CONTEXT:
        diff.type = diff_line_t::Type::CONTEXT;
        break;
    case GIT_DIFF_LINE_ADDITION:
        diff.type = diff_line_t::Type::ADDITION;
        break;
    case GIT_DIFF_LINE_DELETION:
        diff.type = diff_line_t::Type::DELETION;
        break;
    case GIT_DIFF_LINE_CONTEXT_EOFNL:
        diff.type = diff_line_t::Type::CONTEXT_NO_NEWLINE;
        break;
    case GIT_DIFF_LINE_ADD_EOFNL:
        diff.type = diff_line_t::Type::ADDITION_NEWLINE;
        break;
    case GIT_DIFF_LINE_DEL_EOFNL:
        diff.type = diff_line_t::Type::DELETION_NEWLINE;
        break;

    case GIT_DIFF_LINE_FILE_HDR:
    case GIT_DIFF_LINE_HUNK_HDR:
    case GIT_DIFF_LINE_BINARY:
        UNEXPECTED("Invalid line origin");
        break;
    }

    file_hunk.lines.push_back(diff);

    return 0;
}

std::optional<conflict_diff_t> create_conflict_diff(
    git_repository* repo, const git_index_entry* ancestor, const git_index_entry* ours, const git_index_entry* theirs
) {
    assert(repo != nullptr);

    // handle deletion/addition of file
    if (ours == nullptr || theirs == nullptr) {
        conflict_diff_t conflict;
        conflict.deleted_file = true;

        if (ours == nullptr && theirs != nullptr) {
            conflict.diff = "<<<<<<< (deleted)\n";
            conflict.diff += "=======\n";
            conflict.diff += "(File exists only in their commit)\n";
            conflict.diff += ">>>>>>> their\n";

        } else if (ours != nullptr && theirs == nullptr) {
            conflict.diff = "<<<<<<< ours\n";
            conflict.diff += "(File exists only in our commit)\n";
            conflict.diff += "=======\n";
            conflict.diff += ">>>>>>> (deleted)\n";
        }

        return conflict;
    }

    git_merge_file_result result;
    git_merge_file_options opts = GIT_MERGE_FILE_OPTIONS_INIT;

    opts.flags |= GIT_MERGE_FILE_STYLE_MERGE;
    opts.our_label      = "ours";
    opts.ancestor_label = "base";
    opts.their_label    = "theirs";

    int err = git_merge_file_from_index(&result, repo, ancestor, ours, theirs, &opts);
    if (err != 0) {
        return std::nullopt;
    }

    if (result.ptr != nullptr && result.len > 0) {
        conflict_diff_t conflict {
            .diff { result.ptr, result.len },
            .deleted_file = false,
        };

        git_merge_file_result_free(&result);
        return conflict;
    }

    git_merge_file_result_free(&result);
    return std::nullopt;
}

}
