#pragma once
#include <stdint.h>

// The song being edited, treated like a document in a PC application: which
// file it is, and whether it has changes that file doesn't.

// An edit (ServerPairing::sendSongPatch / sendNoteSet / an un-named
// sendSongToServer, the drum imports): the song is unsaved, and the 30 s
// autosave countdown restarts.
void markSongDirty();
// Saved, or the edits discarded / replaced by another song.
void markSongClean();
// The song has changes its file doesn't — any change, for an untitled song.
// Autosave drafts don't count: they are not the song's file.
bool songIsDirty();

// The autosave countdown: an edit made at least delayMs ago that no draft has
// been sent for yet.
bool songAutosaveDue(uint32_t now, uint32_t delayMs);
void songAutosaveSent();         // a draft went off; the song is still unsaved
void songAutosaveRetryLater();   // not sent, or the draft failed: try again a full delay later

// The opened file: the one the song was loaded from or last saved as, without
// ".mgt"; "" for a song with no file (after NEW).  SAVE writes it.
const char* songOpenedFile();
void        songSetOpenedFile(const char* stem);
// Take the opened file and the unsaved state from the song push the server
// just completed (call when its copySong() succeeds).
void songAdoptPushed();
