#pragma once

#include "core/git/diff.h"

#include <sstream>
#include <string>

namespace core::patch {

/**
 * @brief Splits a diff patch into selected and unselected parts.
 */
class PatchSplitter {
public:
    /**
     * @brief Represents selection state of a file or patch.
     */
    enum FileState {
        UNKNOWN       = 0,
        ALL_SELECTED  = 0b01,
        NONE_SELECTED = 0b10,
        SOME          = ALL_SELECTED | NONE_SELECTED,
    };

    PatchSplitter() = default;

    /**
     * @brief Begins processing a diff file.
     *
     * Only ADDED, MODIFIED, DELETED, MOVED and COPIED files are supported.
     * DELETED, MOVED and COPIED must be selected as a whole file.
     *
     * @param header Diff file header.
     * @param state Initial selection state.
     *
     * @return True if file can be processed.
     */
    bool file_begin(const git::diff_files_header_t& header, FileState state = FileState::UNKNOWN);

    /**
     * @brief Processes a diff line within a hunk.
     *
     * @param line Diff line.
     * @param hunk Parent hunk. Must be the same object for every line of the hunk.
     * @param selected Whether the line is selected.
     */
    void process(const core::git::diff_line_t& line, const git::diff_hunk_t& hunk, bool selected);

    /**
     * @brief Ends processing of current file.
     *
     * @return False if a DELETED, MOVED or COPIED file was only partially selected.
     *         Nothing is added to the patch in that case.
     */
    [[nodiscard]] bool file_end();

    /**
     * @brief Marks current file as not selected.
     */
    void not_selected_file() {
        m_patch_selection = static_cast<FileState>(m_patch_selection | FileState::NONE_SELECTED);
    }

    /**
     * @brief Checks if the patch is fully selected or fully unselected.
     */
    [[nodiscard]] bool is_whole_patch() const {
        return m_patch_selection == FileState::ALL_SELECTED || m_patch_selection == FileState::NONE_SELECTED;
    }

    /**
     * @brief Checks if the current file is fully selected or unselected.
     */
    [[nodiscard]] bool is_whole_file() const {
        return m_file.selection == FileState::ALL_SELECTED || m_file.selection == FileState::NONE_SELECTED;
    }

    /**
     * @brief Gets the resulting patch as a string.
     */
    [[nodiscard]] const std::string& get_patch() const { return m_patch; }

private:
    struct {
        const git::diff_files_header_t* header = nullptr;
        FileState selection                    = FileState::UNKNOWN;
        std::string patch;
        int offset    = 0;
        bool used     = false;
        bool complete = false;
    } m_file;

    struct {
        const git::diff_hunk_t* src = nullptr;
        std::string body;
        int added      = 0;
        int removed    = 0;
        bool last_kept = false;
    } m_hunk;

    FileState m_patch_selection = FileState::UNKNOWN;
    std::string m_patch;

    void create_hunk();
    [[nodiscard]] std::string make_header() const;

    static constexpr bool is_whole_file_only(git::diff_files_t::State state) {
        switch (state) {
        case git::diff_files_t::State::DELETED:
        case git::diff_files_t::State::MOVED:
        case git::diff_files_t::State::COPIED:
            return true;
        default:
            return false;
        }
    }
};

}
