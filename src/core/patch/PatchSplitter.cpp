#include "core/patch/PatchSplitter.h"

#include "core/git/diff.h"
#include "core/git/types.h"
#include "utils/todo.h"

#include <iostream>

#include <QMessageBox>
#include <QString>

namespace core::patch {

using git::diff_files_header_t;
using git::diff_files_t;
using git::diff_hunk_t;
using git::diff_line_t;

bool PatchSplitter::file_begin(const diff_files_header_t& header, FileState state) {

    using State = diff_files_t::State;

    m_file = {
        .header    = &header,
        .selection = state,
        .patch     = { },
        .complete  = state == FileState::ALL_SELECTED,
    };

    m_hunk = { };

    switch (header.state) {
    case State::ADDED:
    case State::MODIFIED:
        break;
    case State::DELETED:
    case State::MOVED:
    case State::COPIED:
        assert(state != FileState::SOME);
        break;

    case State::UNMODIFIED:
    case State::IGNORED:
    case State::UNTRACKED:
    case State::TYPECHANGE:
    case State::UNREADABLE:
    case State::CONFLICTED:
        return false;
    }

    m_file.used = state == FileState::ALL_SELECTED || state == FileState::SOME;
    return true;
}

std::string PatchSplitter::make_header() const {
    using State = diff_files_t::State;

    const auto& header   = *m_file.header;
    const auto& old_file = header.old_file;
    const auto& new_file = header.new_file;

    const bool has_hunks    = !m_file.patch.empty();
    const bool mode_changed = m_file.complete && old_file.mode != new_file.mode;

    const bool needs_index = m_file.complete && !git_oid_equal(&old_file.id, &new_file.id);

    const auto& old_path = header.state == State::ADDED ? new_file.path : old_file.path;
    const auto& new_path = header.state == State::DELETED ? old_file.path : new_file.path;

    const std::string a_path = "a/" + old_path;
    const std::string b_path = "b/" + new_path;

    std::string out;

    //-- helpers -------
    const auto put = [&out]<typename... Args>(std::format_string<Args...> fmt, Args&&... args) {
        std::format_to(std::back_inserter(out), fmt, std::forward<Args>(args)...);
    };

    const auto put_index = [&](bool with_mode) {
        if (!needs_index) {
            return;
        }

        put("index {}...{}", git::format_oid(&old_file.id).data(), git::format_oid(&new_file.id).data());
        if (with_mode) {
            // octal mode
            put(" {:06o}", new_file.mode);
        }

        out += '\n';
    };

    const auto put_markers = [&](std::string_view from, std::string_view to) {
        if (has_hunks) {
            put("--- {}\n+++ {}\n", from, to);
        }
    };

    const auto put_mode_change = [&] {
        if (mode_changed) {
            put("old mode {:06o}\nnew mode {:06o}\n", old_file.mode, new_file.mode);
        }
    };
    //------------------

    put("diff --git {} {}\n", a_path, b_path);

    switch (header.state) {
    case State::ADDED:
        put("new file mode {:06o}\n", new_file.mode);
        put_index(false);
        put_markers("/dev/null", b_path);
        break;

    case State::MODIFIED:
        put_mode_change();
        put_index(!mode_changed);
        put_markers(a_path, b_path);
        break;

    case State::DELETED:
        put("deleted file mode {:06o}\n", old_file.mode);
        put_index(false);
        put_markers(a_path, "/dev/null");
        break;

    case State::MOVED:
    case State::COPIED: {
        const std::string_view word = header.state == State::MOVED ? "rename" : "copy";

        put_mode_change();
        put(
            "similarity index {}%\n{} from {}\n{} to {}\n", header.similarity, word, old_file.path, word, new_file.path
        );
        put_index(!mode_changed);
        put_markers(a_path, b_path);
        break;
    }
    case State::UNMODIFIED:
    case State::IGNORED:
    case State::UNTRACKED:
    case State::TYPECHANGE:
    case State::UNREADABLE:
    case State::CONFLICTED:
        std::unreachable();
    }

    return out;
}

bool PatchSplitter::file_end() {
    create_hunk();

    // a partial patch from DELETED/MOVED/COPIED
    if (m_file.used && is_whole_file_only(m_file.header->state) && !m_file.complete) {
        return false;
    }

    m_patch_selection = static_cast<FileState>(m_patch_selection | m_file.selection);

    if (m_file.used) {
        m_patch += make_header();
        m_patch += m_file.patch;
    }

    return true;
}

void PatchSplitter::process(const diff_line_t& line, const diff_hunk_t& hunk, bool selected) {
    if (m_hunk.src != &hunk) {
        create_hunk();
        m_hunk.src = &hunk;
    }

    const auto put_line
        = [&](char prefix) { std::format_to(std::back_inserter(m_hunk.body), "{}{}\n", prefix, line.content); };

    const auto mark_selected = [&]() {
        m_file.selection = static_cast<FileState>(m_file.selection | FileState::ALL_SELECTED);
        m_file.used      = true;
    };

    const auto mark_skipped = [&]() {
        m_file.selection = static_cast<FileState>(m_file.selection | FileState::NONE_SELECTED);
        m_file.complete  = false;
    };

    switch (line.type) {
    case diff_line_t::Type::CONTEXT:
        put_line(' ');
        m_hunk.last_kept = true;
        break;

    case diff_line_t::Type::ADDITION:
        if (selected) {
            put_line('+');
            m_hunk.added += 1;
            mark_selected();
        } else {
            mark_skipped();
        }
        break;
    case diff_line_t::Type::DELETION:
        if (selected) {
            put_line('-');
            m_hunk.removed += 1;
            mark_selected();
        } else {
            put_line(' ');
            mark_skipped();
        }
        m_hunk.last_kept = true;
        break;
    case diff_line_t::Type::CONTEXT_NO_NEWLINE:
    case diff_line_t::Type::ADDITION_NEWLINE:
    case diff_line_t::Type::DELETION_NEWLINE:
        if (m_hunk.last_kept) {
            m_hunk.body += "\\ No newline at end of file\n";
        }
        break;
    }
}

void PatchSplitter::create_hunk() {
    if (m_hunk.src != nullptr && (m_hunk.added != 0 || m_hunk.removed != 0)) {
        const int old_start = m_hunk.src->old_file.offset;
        const int old_count = m_hunk.src->old_file.count;

        const int delta     = m_hunk.added - m_hunk.removed;
        const int new_count = old_count + delta;

        const int old_first = old_count == 0 ? old_start + 1 : old_start;
        const int new_first = old_first + m_file.offset;
        const int new_start = new_count == 0 ? new_first + 1 : new_first;

        std::format_to(
            std::back_inserter(m_file.patch),
            "@@ -{},{} +{},{} @@\n{}",
            old_start,
            old_count,
            new_start,
            new_count,
            m_hunk.body
        );

        m_file.offset += delta;
    }

    // reset hunk
    m_hunk = { };
}

}
