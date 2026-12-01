#pragma once
// =====================================================================================
//  EditHistory: snapshot-based undo / redo of the note editor's edits (MESSAGE THREAD ONLY).
//
//  Before every edit the editor calls checkpoint(session) with the state BEFORE the edit; undo()
//  restores the latest checkpoint and keeps the current state for redo(). A drag records one
//  checkpoint at its start (begin/commit), so the whole drag is one undo step.
//  Snapshots are NoteSession::EditState (notes, ids, detail); captured frames are not part of it.
//  When captured material changes the notes (NoteSession::materialRevision()), the history no
//  longer applies and is cleared (sync()).
//  Memory: at most maxSteps snapshots and maxBytes in total (oldest dropped first).
// =====================================================================================
#include "NoteSession.h"

#include <deque>

namespace polytune::notes {

class EditHistory
{
public:
    size_t maxSteps = 100;
    size_t maxBytes = size_t (96) << 20;

    // Call before an edit (the session still holds the state before it). Clears the redo list.
    void checkpoint (const NoteSession& s)
    {
        sync (s);
        push (undo_, s.editState());
        redo_.clear();
        trim();
    }

    // Two-phase checkpoint for drags: begin() snapshots, commit() records it if anything changed.
    void begin (const NoteSession& s) { sync (s); pending_ = s.editState(); pendingRev_ = s.revision(); hasPending_ = true; }
    void commit (const NoteSession& s)
    {
        if (! hasPending_) return;
        hasPending_ = false;
        if (s.revision() == pendingRev_ || s.materialRevision() != material_) return;
        push (undo_, std::move (pending_));
        redo_.clear();
        trim();
    }
    void cancel() { hasPending_ = false; }

    bool canUndo (const NoteSession& s) { sync (s); return ! undo_.empty(); }
    bool canRedo (const NoteSession& s) { sync (s); return ! redo_.empty(); }

    bool undo (NoteSession& s)
    {
        sync (s);
        if (undo_.empty()) return false;
        push (redo_, s.editState());
        s.restoreEditState (undo_.back());
        undo_.pop_back();
        material_ = s.materialRevision();
        return true;
    }

    bool redo (NoteSession& s)
    {
        sync (s);
        if (redo_.empty()) return false;
        push (undo_, s.editState());
        s.restoreEditState (redo_.back());
        redo_.pop_back();
        material_ = s.materialRevision();
        return true;
    }

    void clear() { undo_.clear(); redo_.clear(); hasPending_ = false; }
    size_t undoSteps() const { return undo_.size(); }
    size_t redoSteps() const { return redo_.size(); }

    // Drops the history when captured material changed the notes since it was recorded.
    void sync (const NoteSession& s)
    {
        if (s.materialRevision() != material_) { clear(); material_ = s.materialRevision(); }
    }

private:
    static void push (std::deque<EditState>& d, EditState st) { d.push_back (std::move (st)); }
    void trim()
    {
        size_t bytes = 0;
        for (const auto& e : undo_) bytes += e.bytes();
        for (const auto& e : redo_) bytes += e.bytes();
        while (! undo_.empty() && (undo_.size() > maxSteps || bytes > maxBytes))
        {
            bytes -= undo_.front().bytes();
            undo_.pop_front();
        }
    }

    std::deque<EditState> undo_, redo_;
    EditState pending_;
    uint64_t pendingRev_ = 0;
    bool hasPending_ = false;
    uint64_t material_ = ~uint64_t (0);
};

} // namespace polytune::notes
