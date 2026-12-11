# Tracker commands in MoTrack

Where each of Tracker's commands is in MoTrack. MoTrack keeps Tracker's workflows and may lay them out differently
(the maintainer's decision of 2026-11-22). The [user guide](../README.md) describes the differences. This list
starts with the commands for tracks ([track-ui.md §3](track-ui.md#3-tracker-workflows-and-command-map)); I3
completes it from A2's menu inventory.

Tracker's commands were read from its sources at
[`34b1b503`](https://github.com/OpenSourcePhysics/tracker/tree/34b1b503f6cb55bee031d64ea916bf4f3262504d/src/org/opensourcephysics/cabrillo/tracker/)
(`TrackerPanel`, `TTrackBar`, `TrackControl`, `TTrack`, `PointMass`, `TMenuBar`, `TActions`).

## Tracks

| Tracker command and where it is | MoTrack |
| --- | --- |
| Track ▸ New ▸ Point Mass or Vector; the track control's New button | Tracks → New point mass or New vector; **New** in the track list; the toolbar |
| Track ▸ New ▸ other kinds, Clone, Measuring Tools, Calibration Tools | Not yet: each comes with the slice that lets MoTrack edit that kind of track |
| Track ▸ Select; the track bar's Select button | The track list; the toolbar's track box |
| A track's menu, from the track bar's track button, a track control button or a right-clicked step | Right-click a track in the list: its fields (Rename track…, Set mass… for a point mass), then Delete track |
| Show or hide the track control | View → Tracks and View → Inspector |
| Name… (the Set Name dialog) | The inspector's **Name**; Tracks → Rename track…, F2 in the list and the list's right-click menu put the cursor there |
| The track bar's mass field "m" | The inspector's **Mass**; Tracks → Set mass… and the list's right-click menu put the cursor there |
| Color…, Footprints, Visible, Locked, Notes…; Autostep, Automark, Clear Steps | Not yet: they come to the inspector and the right-click menu with C2 |
| Define… | Not yet: the Data Builder (C8, I5) |
| Delete; Edit ▸ Delete ▸ *track* | Tracks → Delete track; the Delete key in the list; the list's right-click menu |
| Delete Selected Step; Edit ▸ Delete ▸ Selected Step | Tracks → Delete mark on this frame (the displayed frame) |
| Edit ▸ Delete ▸ All Tracks | Not yet |
| Edit ▸ Undo and Redo, named after the edit | Edit → Undo and Redo, named after the step, such as "Undo Mass of Ball" |
| The track bar's point fields (step, t, x, y, r, θ) | The inspector's **Frame** section, in image pixels and read-only until C2 |
| Autotracker… | Tracks → AutoTracker |
