# Co-working with Astra

The landscape and portrait backgrounds share one design. The desktop, filtered facecam, Chatty, stickers and alerts are separate Pulse Weaver sources. The frame goes behind them and contains no camera feeds, account data or network calls to Lumia.

## Editing during a show

Use the installed **show-graphics/astra-coworking** folder as the working copy. Keep **astra.html** in its parent folder. Both local browser sources point to that file. It loads the current design from disk and checks for a new version about every two seconds. No server or browser refresh is needed after the first load.

1. Change the words, colours or motion in **Data.json**. For larger changes edit **HTML.html**, **CSS.css** and **JS.js**. Keep the root element, the ready marker set after drawing, and the two camera and desktop rectangles. **Configs.json** defines the Lumia input controls. Keep its field names and types matched to Data.json.
2. Run `node studio.cjs preview`. Open **exports/Preview.html** to review both sizes. This screen only shows the background. A preview window on your captured desktop will be visible to viewers.
3. Run `node studio.cjs take` when ready. Both sources read the same atomic file. Each replaces its own frame once the new one has drawn. A syntax error blocks the write. A replacement that never signals ready is discarded after four seconds. Visually wrong edits still need review.
4. Run `node studio.cjs undo` to swap the last two local versions. Undo changes the on-air selection only. Fix or revert the editable files before the next take.

A typical Codex instruction is “Change the topic to Designing a raid alert in the installed Astra project. Preview both sizes, then take it live. Keep the camera and desktop in place.” If using a repository checkout instead, pass the installed astra-coworking directory as the second argument after `take` or `undo`. That updates the live payload only. Keep the editable copies in sync.

## Installation and exports

Use Node.js 20 or later. There are no package dependencies. Copy the source folder to **show-graphics/astra-coworking**. Run `node studio.cjs install` there once while offline. This installs the parent **astra.html** and saves an existing non-Astra file as **live/pre-install.html**. Load the parent as a local browser source at 1920 × 1080 and 1080 × 1920. Existing sources already displaying an older static file pick up the local loader on their next load.

Every preview or take regenerates these files in **exports**.

- **Lumia-wide.json** and **Lumia-portrait.json** are portable Lumia overlay definitions. Each has one full-size Custom layer. For manual transfer, create a matching canvas in Lumia and use the HTML, CSS, JS, Configs and Data fields from the source folder. Keep the overlay behind video in Pulse Weaver. Uploading or publishing to Lumia is a separate step.
- **PulseWeaver-wide.json** and **PulseWeaver-portrait.json** are native custom-code documents for the Pulse Weaver overlay store. They are independent snapshots. The live Look uses the local file so edits can be previewed without publishing over a Studio project. Do not replace a complete overlay library with a single document.
- **frame.html** is a standalone copy of the current draft. It has no live loader.

## Placement in the Co-working Look

All coordinates are pixels measured from the top left.

| Canvas | Desktop | AI facecam |
| --- | --- | --- |
| 1920 × 1080 | 1568 × 882 at (22, 22) | 286 × 268 at (1612, 22) |
| 1080 × 1920 | 1056 × 594 at (12, 804) | 1040 × 594 at (20, 20) |

Keep credentials, captures and local Studio settings out of the source folder. Rebuild exports with `node studio.cjs preview` after checking out the source.
