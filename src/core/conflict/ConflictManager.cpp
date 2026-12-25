#include "core/conflict/ConflictManager.h"

#include "core/conflict/conflict_iterator.h"
#include "core/git/types.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include <git2/blob.h>
#include <git2/commit.h>
#include <git2/errors.h>
#include <git2/index.h>
#include <git2/oid.h>
#include <git2/sys/errors.h>
#include <git2/tree.h>
#include <git2/types.h>

namespace core::conflict {

bool ConflictManager::is_resolved(
    const git_index_entry* ancestor, const git_index_entry* their, const git_index_entry* our
) {
    ConflictEntry entry;

    if (ancestor != nullptr) {
        entry.ancestor_id = git_oid_tostr_s(&ancestor->id);
    }

    if (their != nullptr) {
        entry.their_id = git_oid_tostr_s(&their->id);
    }

    if (our != nullptr) {
        entry.our_id = git_oid_tostr_s(&our->id);
    }

    return is_resolved(entry);
}

bool ConflictManager::is_resolved(const ConflictEntry& entry) { return m_conflicts.contains(entry); }

bool ConflictManager::is_resolved(git::index_t& index) {
    if (git_index_has_conflicts(index.get()) == 0) {
        return true;
    }

    bool resolved = true;

    bool iterator_status = iterate(index.get(), [this, &resolved](entry_data_t entry) -> bool {
        if (!is_resolved(entry)) {
            resolved = false;
            return false;
        }

        return true;
    });

    assert(iterator_status);

    return resolved;
}

bool ConflictManager::apply_resolutions(
    std::span<const ConflictEntry> entries, std::span<const std::string> paths, git_repository* repo, git_index* index
) {
    bool status = apply_resolutions_no_write(entries, paths, repo, index);

    return status && git_index_write(index) == 0;
}

bool ConflictManager::apply_resolutions_no_write(
    std::span<const ConflictEntry> entries, std::span<const std::string> paths, git_repository* repo, git_index* index
) {
    bool status = true;

    assert(entries.size() == paths.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        status &= apply_resolution(paths[i], entries[i], repo, index);
    }

    return status;
}

bool ConflictManager::apply_resolution(
    const std::string& path, const ConflictEntry& entry, git_repository* repo, git_index* index
) {
    auto it = m_conflicts.find(entry);

    if (it == m_conflicts.end()) {
        return true;
    }
    const auto& resolution = it->second;

    std::optional<git_index_entry> ancestor;
    std::optional<git_index_entry> our;
    std::optional<git_index_entry> their;

    {
        const git_index_entry* ancestor_ptr = nullptr;
        const git_index_entry* our_ptr      = nullptr;
        const git_index_entry* their_ptr    = nullptr;

        if (git_index_conflict_get(&ancestor_ptr, &our_ptr, &their_ptr, index, path.c_str()) != 0) {
            return false;
        }

        if (ancestor_ptr != nullptr) {
            ancestor = *ancestor_ptr;
        }

        if (our_ptr != nullptr) {
            our = *our_ptr;
        }

        if (their_ptr != nullptr) {
            their = *their_ptr;
        }
    }

    // The file is deleted
    if (resolution.blob_id.empty()) {
        return true;
    }

    git_oid oid;
    if (git_oid_fromstr(&oid, resolution.blob_id.c_str()) != 0) {
        return false;
    }

    git::blob_t blob;
    if (git_blob_lookup(&blob, repo, &oid) != 0) {
        return false;
    }

    git_index_entry new_entry;
    std::memset(&new_entry, 0, sizeof(git_index_entry));

    git_oid_cpy(&new_entry.id, &oid);
    new_entry.path = path.c_str();
    new_entry.mode = resolution.mode;

    if (git_index_add(index, &new_entry) != 0) {
        return false;
    }

    if (git_index_conflict_remove(index, path.c_str()) != 0) {
        return false;
    }

    return true;
}

const ConflictFileResolution* ConflictManager::get_resolution(const ConflictEntry& entry) const {
    auto it = m_conflicts.find(entry);
    return it != m_conflicts.end() ? &it->second : nullptr;
}

bool ConflictManager::remove_resolution(const ConflictEntry& entry) {
    m_revision += 1;
    return m_conflicts.erase(entry) != 0;
}

void ConflictManager::add_resolution(const ConflictEntry& entry, std::string id, std::uint32_t mode) {
    m_revision += 1;
    m_conflicts[entry] = { .blob_id = id, .mode = mode };
}

git::tree_t ConflictManager::replace_trees_resolution(const ConflictTrees& conflict, git::tree_t&& resolution) {
    m_revision += 1;

    git::tree_t current;

    auto it = m_trees.find(conflict);
    if (it != m_trees.end()) {
        current    = std::move(it->second);
        it->second = std::move(resolution);
    } else {
        m_trees.emplace(conflict, std::move(resolution));
    }

    return current;
}

git_tree* ConflictManager::get_trees_resolution(const git_tree* old_tree, const git_commit* new_commit) {
    ConflictTrees conflict;

    conflict.parent_tree_id = git::format_oid_to_str<git::OID_SIZE>(git_tree_id(old_tree));
    conflict.commit_id      = git::format_oid_to_str<git::OID_SIZE>(git_commit_id(new_commit));

    return get_trees_resolution(conflict);
}

const git_oid* ConflictManager::get_trees_resolution_id(const git_tree* old_tree, const git_commit* new_commit) const {
    ConflictTrees conflict;

    conflict.parent_tree_id = git::format_oid_to_str<git::OID_SIZE>(git_tree_id(old_tree));
    conflict.commit_id      = git::format_oid_to_str<git::OID_SIZE>(git_commit_id(new_commit));

    return get_trees_resolution_id(conflict);
}

git_tree* ConflictManager::get_trees_resolution(const ConflictTrees& conflict) {
    auto it = m_trees.find(conflict);
    if (it != m_trees.end()) {
        return it->second.get();
    }

    return nullptr;
}

const git_oid* ConflictManager::get_trees_resolution_id(const ConflictTrees& conflict) const {
    auto it = m_trees.find(conflict);
    if (it != m_trees.end()) {
        git_tree* tree = it->second.get();
        if (tree != nullptr) {
            return git_tree_id(tree);
        }
    }

    return nullptr;
}
}
