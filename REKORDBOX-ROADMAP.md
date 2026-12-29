> This document was generated autonomously by an AI agent for human review.

# Rekordbox and OneLibrary roadmap

[Mixxx issue #15556 — Add OneLibrary support](https://github.com/mixxxdj/mixxx/issues/15556)

**First priority — edit during a live set without interrupting playback.**
A DJ should be able to rate the playing track, add a comment, drag several
songs into a playlist and load the next deck while the USB is still saving.
Keep USB writes experimental and opt-in through human review.

This is a working plan for `feature/rekordbox-comment-editing`. It distinguishes
local development from features available in a released version of Mixxx.

## Completed on this branch

### Committed baseline · `4484907390`

- [x] Read existing OneLibrary exports and display tracks and playlists in Mixxx.
- [x] Edit title, artist, album, genre, comment, rating, year and track number
  in the track table. Support local metadata copies and separately enabled USB writes.

### Working tree · awaiting human review

- [x] Review discrepancies in artist, album and genre references between paired
  legacy and OneLibrary exports and support targeted repair.
- [x] Create, rename and delete playlists from the device sidebar. Drag a playlist
  to reorder it or move it into an existing folder on the same device.
- [x] Add and remove playlist entries from the track menu. Drag tracks already on
  the device to another playlist without removing them from the source.
- [x] Reorder songs in the track table with search cleared and **#** sorted ascending.
- [x] Remove the separate playlist manager and automatic database backups.
  Retain device identity checks, stale-file detection, atomic replacement,
  readback verification and an attempted rollback if verification fails.

Playlist edits write directly to the enabled device. A local metadata copy does
not provide playlist staging or undo. Keep future operations in the existing
sidebar, table, context menus and status area.

### Evidence and limits

- 34 Rekordbox tests passed across four suites in the Windows development build.
- On the E: test USB, Mixxx created, moved, renamed and deleted a temporary
  playlist, copied three tracks, reordered them and removed one entry.
  rekordbox 7.3 showed the new playlist position and song order, then confirmed
  deletion on a subsequent launch.
- After cleanup, both device databases matched the original main database for
  eight playlists, 237 ordered memberships and the checked title, artist, album
  and genre fields across 234 tracks. No new automatic backups appeared.
- Cross-folder moves have automated coverage. The test USB had no playlist folders.
  A human playback test on a real DJ setup is still pending.

## Performance work in priority order

The [playlist handler](src/library/rekordbox/rekordboxfeature.cpp)
uses a serialized background pool for writes. [OneLibrary operations](src/library/rekordbox/onelibrary.cpp)
decrypt, validate, edit, re-encrypt and verify it. The [save path](src/library/rekordbox/commentlab.cpp)
checks the source, replaces the file and reads it back. The device refresh clears
cached tables and rebuilds the sidebar branch before a background parse.
The relative cost of CPU work, USB I/O and refresh is still unknown.

Enable diagnostic timing before launching Mixxx with
`QT_LOGGING_RULES=mixxx.rekordbox.timing.info=true`. Launch with
`--log-level info` to also see timings on the console. The log reports elapsed
milliseconds for nested operations, including encryption, SQLite work, file
replacement and verification, and UI refresh. A 50 ms UI heartbeat reports
gaps over 100 ms. Timings overlap and should not be added together. Logging
can affect measurements, so compare against a run with diagnostics disabled.
Two manual metadata saves on the FAT32 test USB took 3,754 and 4,293 ms.
File replacement took 3,139 and 3,660 ms respectively. Metadata processing
took 413 and 427 ms, and the UI completion handler took under 1 ms. The
original database hashes were restored afterward. Playback under load and
larger-library measurements remain pending.

A subsequent desktop playback smoke test loaded a track from the test USB
and saved and restored its comment while the deck position advanced. Saves
took 1,188 and 2,216 ms. The original database hashes were restored. This
test did not measure audio underruns or controller latency and did not cover
the 15-minute live-set target.

### P0 · Live-set acceptance test

These are proposed targets for this branch. Measurements are pending.
Use the same controller, audio buffer, library and USB for a playback-only
baseline and a 15-minute run with edits. Play from the USB being edited.

- [ ] **Audio and controls.** Require zero audible dropouts and zero additional
  audio buffer underruns relative to the baseline. While saves are pending,
  browse, load the idle deck, cue, seek and mix. Check for missed or delayed
  controller inputs. Keep database work and waits out of the audio callback.
- [ ] **Visible feedback.** Measure from accepting a cell edit or drop to the
  first repaint showing the change as pending. Target 100 ms or less at the
  95th percentile across at least 100 edits. Record the worst delay and USB
  completion time separately. Keep focus and selection usable throughout.
- [ ] **Continuous editing.** Include a burst of 10 edits in 10 seconds with a
  deliberately slow save. Rate and comment on the same song, add several
  tracks and reorder them before the first write finishes. Accept each action
  without waiting for the previous save. Show pending and failed changes
  inline, with no success dialogs. Mark changes saved only after persistence.
- [ ] **Final state.** Time how long the queue takes to drain after the burst.
  Reopen in rekordbox and compare metadata, membership, order and intentional
  repeats with the action log. Check that a late save never overwrites a newer
  on-screen edit and that a failed save identifies which edits remain unsaved.

### P0 · Measure and remove UI stalls

1. [ ] **Establish a baseline.** Time device checks, reading, decryption, database
   validation and mutation, encryption, replacement and readback, cache refresh
   and time until the selection is usable. Measure the longest gap between UI
   events separately from total save time. Run repeated rename, track drop,
   reorder and metadata edits against comparable local and USB libraries.
   Record typical and worst observed times, database size and build configuration.
2. [x] **Move slow work off the UI thread.** Capture the requested change, stable
   IDs and expected state on the UI thread. Use a background worker with its own
   database connection. Keep dialogs and model updates on the UI thread.
   Allow one active writer per device. Recheck identity and source state before
   replacement. Show pending, successful and failed saves through existing UI.
3. [ ] **Prove responsiveness and failure handling.** Repeat the baseline during
   playback, seeking, browsing and deck loading. Simulate slow writes, unplugging,
   a changed source, a failed commit and closing Mixxx during a save. Confirm
   controls respond throughout, playback stays uninterrupted, failed edits are
   visible and stale results never update a replacement device.

4. [ ] **Queue consecutive edits per device.** Metadata values now appear
   immediately in the table, with pending values italicized. Earlier completions
   preserve newer pending values. Playlist requests now wait for the active
   write and device refresh. Renames update queued references to the same
   playlist. The sidebar title shows pending writes and queued requests without
   changing selection. A failed operation cancels the remaining requests. Playlist
   changes still appear after refresh and stale reorder positions require a
   retry. Apply pending changes in order
   to the displayed model. Serialize USB writes per device. Make outstanding
   writes visible before eject or shutdown. Test rapid reorders, rename followed
   by deletion, repeated tracks and failure halfway through a queue.

### P1 · Reduce work per edit

5. [ ] **Refresh only affected rows and sidebar nodes.** Preserve selection,
   scroll position, expanded folders, sort and search. Reserve a full reload
   for inconsistent state or recovery. Compare incremental results with a fresh
   import, including repeated songs and moves between folders.
6. [ ] **Remove measured duplicate work.** Reuse validated data within a single
   operation where safe. Retain source checks immediately before replacement
   and independent verification afterward. Run the same timing and integrity
   tests and document the change in total save time.

7. [ ] **Batch compatible edits.** Compare physical writes and queue drain time
   with sequential saves. Combine changes only when the reopened library
   matches the result of applying each edit in order.

## Additional work before wider USB testing

These are proposed acceptance criteria for this branch. Maintainers have yet
to agree on the scope of the upstream contribution.

### P1 · Make the write destination and recovery steps clear

- [ ] **Correct the test instructions.** The earlier Windows test notes describe
  automatic backups. Identify the build each launcher starts and label those
  notes with the matching revision. Use a disposable test library. Automatic
  backups are intentionally out of scope for the live editing workflow.
- [ ] **Show where an edit will go.** Check a fresh profile, local-copy mode
  and direct USB mode after restart. Display the device, export format and
  destination before editing. With writes disabled, verify that both USB
  databases stay byte-for-byte unchanged and playlist actions cannot write.
  Explain what happens to local edits when switching modes or reconnecting.
- [ ] **Test recovery without risking a show library.** Inject a full disk,
  write protection, failed readback and failed rollback using test fixtures.
  Distinguish an unchanged file, a verified restore and an unknown device
  state in the error message. After an unverified rollback, block further
  writes until the device has been checked. Rehearse restoring a known-good
  copy with both apps closed and verify it after reopening.

### P1 · Verify compatibility and everyday editing

- [ ] **Define behavior on dual-format devices.** Test legacy-only,
  OneLibrary-only and paired exports. For each edit, record which database
  changed and what each reader displays. Include a pair with conflicting
  metadata and mismatched track IDs. Skip ambiguous repairs and show which
  tracks were skipped. Verify that a second repair makes no further changes.
- [ ] **Exercise the actual table editors.** Check blank and multiline comments,
  accented and non-Latin names, long titles, clearing a rating, numeric limits
  and cancelling an edit. Reopen both apps and compare accepted values.
  Rejected or cancelled edits must leave the original values intact. Confirm
  that edits leave MP3 tags and analysis files untouched.
- [ ] **Check competing access.** Open rekordbox between selecting a track
  and saving it. Repeat with a pending SQLite journal and with a different
  device mounted at the same path. Reject unsafe writes, refresh after the
  conflict clears and require a fresh edit against the current device.
- [ ] **Record a hardware round trip.** List the player model, firmware,
  filesystem and export format. Confirm browse, search, track loading,
  playlist order, cue positions and beatgrid alignment before and after an
  edit. Record desktop and player results separately.

### P2 · Prepare a reviewable contribution

- [ ] Agree with maintainers on an initial scope for #15556. Separate reading
  existing exports, editing metadata, changing playlists and repairing paired
  exports so each change can be reviewed and tested independently.
- [ ] Build with and without optional OneLibrary dependencies. Check that
  unsupported builds retain legacy browsing and explain unavailable actions.
  Run the focused suites on Windows, macOS and Linux using synthetic fixtures.
  Report skipped snapshot and device tests separately from passes.
- [ ] Review dependency licensing, distribution constraints and handling of
  sensitive data with maintainers before release. Keep personal USB snapshots,
  media, local paths and device identifiers out of shared test artifacts.
- [ ] Document the supported operations, the difference between export
  metadata and audio tags, and how to recover after an interrupted save.
  Check that new actions are keyboard accessible and translatable.

For each test run, record the commit and any local changes, OS, Mixxx build,
rekordbox version, device format, operation, expected and observed results,
and whether the original library was restored. Mark untested cases explicitly.

## Human review before committing

- [ ] Review the working diff, including shared sidebar and track-table changes.
  Exercise regular Mixxx playlists, crates, deck loading and read-only devices.
- [ ] Repeat the USB round trip with nested folders, duplicate tracks, multiple
  selected rows, filtered results and a larger library. Check that unrelated
  tracks, playlist positions and audio files stay intact.
- [ ] Recheck all eight metadata fields after closing and reopening each app,
  especially artist, album and genre on devices with both export formats.
- [ ] Record P0 results on a real DJ setup with the audio device, buffer size,
  USB medium and any glitches observed. Review remaining risks before the
  human developer commits, pushes or submits a pull request.

## Remaining scope of issue #15556

- [ ] Verify import of playlists, cues and beatgrids into the Mixxx collection
  from OneLibrary-only devices. Track gaps separately from legacy export support.
- [ ] Export native Mixxx playlists, audio, cues and beatgrids to an existing
  OneLibrary device. Check file paths, duplicate handling and playback on hardware.
- [ ] Create a new OneLibrary database on a clean, already formatted USB drive
  and verify that rekordbox and compatible players can read it.
- [ ] Test libraries created by other DJ applications. Document supported
  versions, file systems, operating systems and hardware, including cases
  where Mixxx must keep an unfamiliar format read-only.

> This document was generated autonomously by an AI agent for human review.
