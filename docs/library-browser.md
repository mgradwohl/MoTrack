# Library Browser (slice I6)

This is the design and implementation plan for slice I6 of wave 3 in the
[full-port plan](migration-plan.md#implementation-order-and-exit-gates): "Library Browser network, search and cache
(L1)", requirement R24. **Status:** designed ([PR #410](https://github.com/mgradwohl/MoTrack/pull/410)). Eight of its
slices are implemented: the access policy of §4 (I6.1, [PR #432](https://github.com/mgradwohl/MoTrack/pull/432)), the
description HTML sanitizer and page readers (I6.2, [PR #511](https://github.com/mgradwohl/MoTrack/pull/511)), the search grammar (I6.3), content
kinds, file names and ComPADRE query encoding (I6.4, [PR #515](https://github.com/mgradwohl/MoTrack/pull/515)) the
transport with address pinning (I6.5a and I6.5b, [PR #519](https://github.com/mgradwohl/MoTrack/pull/519)) the cache
store (I6.6, [PR #524](https://github.com/mgradwohl/MoTrack/pull/524)), the shared archive rules (I6.20,
[PR #528](https://github.com/mgradwohl/MoTrack/pull/528)) and the archive reader (I6.7, [PR #530](https://github.com/mgradwohl/MoTrack/pull/530)); nothing in the application uses them yet. The maintainer accepted every recommendation of §11. MoTrack has the Qt-free collection
model of slice L1 ([library collections](library-collections.md), `src/library/`, merged) and the transport, cache
store and archive reader of `motrack_library_service`, and no downloads, no search service and no browser window. Sections 2 to 10 describe the intended design in the present tense; names
of new types, files and CMake targets are proposals. §10 says which existing files each slice edits.

The reference is the source of Tracker 6.3.5: OSP
[`d56207b`](https://github.com/OpenSourcePhysics/osp/tree/d56207b0ae737458a31365d368f1c28e4bd3202a) and Tracker
[`dc064f9`](https://github.com/OpenSourcePhysics/tracker/tree/dc064f922fd924826fb42030b9cd5f5bbc720c9f), with the
OSP `swingJS` tip [`d49c6ec`](https://github.com/OpenSourcePhysics/osp/tree/d49c6ecf41f48dc53fa85af1806241b46f7a90b4)
for the changes of [upstream delta](upstream-delta.md) U20. **Everything §1 says about Tracker was read from that
source and the bundled help; nothing was run, and no library content was downloaded.** §12 lists what could not be
verified that way. The [published help page](https://opensourcephysics.github.io/tracker-website/help/library_browser.html)
was read as a secondary source; where it and the 6.3.5 source disagree, §1 says so. What §4 says about Qt's
defaults was read from the Qt 6.8.3 source.

## Requirements

| Requirement or issue | What I6 delivers |
| --- | --- |
| R24 | Local and remote collections, the tree with its metadata and description page, ComPADRE browsing, search, My Library and imported libraries, recent resources, cache management, downloads, opening a resource in a tab, authoring and sharing collection files, the Library Manager; defined offline, cancel and error behavior. |
| R25 | Translated strings with catalogs updated, keyboard access to every command, right-to-left layout, labelled controls. |
| R26 | No network, parsing, caching, hashing or directory scanning on the GUI thread; cancellation; interrupted transfers leave existing files intact; clean shutdown with transfers in flight. |
| [#92](https://github.com/mgradwohl/MoTrack/issues/92) | Downloads are recognized by their content, not by a URL suffix or `Content-Type` alone; bounded, cancellable transfers. |
| [#301](https://github.com/mgradwohl/MoTrack/issues/301), [#300](https://github.com/mgradwohl/MoTrack/issues/300) | Remote collections cannot make MoTrack open local, UNC, `file:` or `jar:` targets silently; description HTML is rendered without scripts; ComPADRE parameters are encoded; sub-library cycles are reported; a library's `cache` value is ignored. |
| [#213](https://github.com/mgradwohl/MoTrack/issues/213), [#266](https://github.com/mgradwohl/MoTrack/issues/266), [#265](https://github.com/mgradwohl/MoTrack/issues/265) | The browser uses L1's corrected ComPADRE attachment choice, record handling and relative paths, and shows the difference. |
| [#86](https://github.com/mgradwohl/MoTrack/issues/86) | The library part of the network inventory: no request before the user opens the browser, a Work offline switch, and a documented list of destinations and of what each request carries. |

The wave-3 exit gate for this slice (former phase 11) is: reference collections and portable experiments open with
relative paths and documents intact; offline and interrupted transfers preserve existing local work.

## Starting point

- `motrack_library` (no Qt, no file or network access) loads, edits and saves `LibraryResource`, `LibraryCollection`
  and `Library` documents byte-compatibly with OSP, maps ComPADRE REST responses to collections, resolves paths as
  OSP does and classifies them (`resolvePathChecked`, `PathKind`). Its Java oracle runs on Linux CI. Its only case
  helper is ASCII; it has no Unicode tables.
- The build finds Qt `Widgets`, `LinguistTools`, `Concurrent` and `Multimedia`. Qt Network is part of the pinned Qt
  6.8.3 SDK but no target links it.
- The workspace opens local files through `WorkspaceWindow::openFiles`, one ordered queue with file-identity checks
  ([opening from the desktop](workspace-sessions.md#opening-from-the-desktop)), and a `.zip` experiment never saves
  into the `.zip`. B2.4a merged while this design was in review
  ([PR #409](https://github.com/mgradwohl/MoTrack/pull/409)); B3 will change `src/main_window.*` again.
- Archives: `motrack_archive` is only an interface target for libarchive and zlib
  ([`MoTrackArchive.cmake`](../cmake/MoTrackArchive.cmake)). The reader with MoTrack's archive rules,
  `TrackerArchive`, is part of `motrack_project`; its header includes `legacy_project.hpp`, and `open` copies the
  archive and extracts every safe member into a temporary folder ([`tracker_archive.hpp`](../src/tracker_archive.hpp)).
  Only `trackerArchiveProjectNames` reads headers without extracting. There is no call that reads one member into
  memory. The rules themselves are in the
  [format guide](native-format.md#unsafe-and-non-project-archive-members): at most 544 MiB of archive, 4096 members
  and 512 MiB expanded; a member whose name is absolute, has a drive or UNC prefix, a backslash, `:` or another
  reserved character, an empty, `.`, `..` or trailing-dot or trailing-space segment, a control or replacement
  character or a reserved device name, or is longer than 512 characters, is never extracted; a name that is not
  UTF-8, an encrypted member, a link or special entry, names that collide after normalization and an unsafe
  `.trk` name reject the archive.
- Camera capture is the precedent for content that arrives from outside a file dialog: it is saved to a visible,
  collision-free file in a MoTrack folder first and then opened through the ordinary path
  ([camera capture](camera-capture.md)).

## 1. What Tracker does

### Files and state

- Tracker creates the browser on first use and registers three sources: the OSP library lists `tracker_library.xml`
  and `shared_library.xml` under `https://opensourcephysics.github.io/resources/CAB/` and the ComPADRE Tracker tree
  with `&OSPPrimary=Subject` ([`getLibraryBrowser`][TF2154], [constants][LB110-130]). The Collections menu shows My
  Library, the ComPADRE library, each OSP library with its sub-libraries, then imported libraries
  ([`refreshCollectionsMenu`][LB420]).
- The user's files are `my_library.xml` (a `Library`), `my_collection.xml` (an empty "My Collection", created with
  the library) and `recent_collection.xml`, all in one OSP folder ([`getBrowser`][LB230-326],
  [`getRecentCollection`][LB827]). That folder is `<home>/My Documents/OSP/` on Windows and `<home>/Documents/OSP/`
  elsewhere **only if it already exists**; otherwise it is the first default search directory:
  `%LOCALAPPDATA%\OSP` on Windows, `~/Library/Application Support/OSP` on macOS, `~/.config/OSP` on Linux, each
  created if missing, then the home directory, then the folder of the launched JAR ([`getOSPPath`][LB3728],
  [`getDefaultSearchPaths`][RT1717-1757]). `<home>` is Java's `user.home` (`$HOME` on Linux), not the system's
  Documents folder, so a Documents folder redirected elsewhere, as OneDrive does, is not where Tracker looks.
- With no tab open the window shows an introduction page ([`getAboutLibraryBrowserText`][LB3222]).
- Closing the browser, with File ▸ Exit (Ctrl+Q) or the window's close button, asks to save edited collections
  (Cancel keeps it open), records the open tabs, rewrites `my_library.xml` whole, including the cache directory in
  use, and hides the window ([`exit`][LB575], [saver][LIB437-439]). Loading a library sets the process cache
  directory from its `cache` property when none is set yet ([loader][LIB510-512]).
- When the browser is next created it reopens the recorded tabs: those with a cached search document first, then
  local paths that exist, then the remaining web paths if the connection test passed ([`LibraryLoader`][LB3309]).

### Opening collections and resources

- A path opens from the Collections menu, File ▸ Open Recent (six entries), File ▸ Open… (Ctrl+O; files and
  folders), the toolbar URL field (Enter or the Open button), or an `.xml` file dropped on the window
  ([`loadTab`][LB770], [`refreshRecentMenu`][LB2317], [`open`][LB2366], [`doCommand`][LB2113],
  [drop handler][LB3874]). A URL without an extension is tried as `<url>/<name>.xml` first.
- [`loadResource`][LB903] decides what a path is: a ComPADRE query, a folder (a "live" collection built from its
  files, with `<name>_info.html` pages, `_`-prefixed names skipped and empty sub-folders left out,
  [`createCollectionFromDirectory`][LB1016]), an XMLControl document of a library class, or a single file wrapped
  in a resource ([`createResource`][LB947]). The Tracker file filter accepts `.trk`, `.trz`, `.pdf`, `.htm(l)`,
  video extensions, any web `.zip`, and a local `.zip` that holds a `.trk` ([`TrackerDLFilter`][LB3752]).
- Each collection is a tab with a tree and an HTML pane; the tab's tool tip is its path. Selecting a node shows its
  page and puts its absolute target in the URL field; the status line and the node's tool tip show its metadata.
  Selecting a ComPADRE subject node loads its records ([selection listener][LTP739], [`loadResources`][CP149]).
  Double-clicking a node, or pressing Open, opens it; a single click on the already selected node asks "Do you want
  to open …?" after 800 ms ([`checkLoadEvent`][LTP785]).
- The description is the node's HTML page when it has one, otherwise generated text with the name, type, a
  thumbnail and lists of child resources ([`getHTMLString`][LTN266]). For an archive or a video without a cached
  thumbnail, Tracker reads the target itself, remote or local, to make one ([`ThumbnailLoader`][LTN784]); when a
  node is loaded or refreshed it also lists the archive's members to find `<name>_info.html` inside it
  ([`NodeLoader`][LTP2230]), and listing a remote archive streams all of it ([`readZipContents`][RL1471]). OSP's
  saver drops an HTML path that lies inside the target archive, so for experiments packaged by Tracker the archive
  is the only place the page and thumbnail live. Pages inside an archive are copied to the cache with their images
  ([`copyHTMLToOSPCache`][RL1093]). The pane is a Swing `JEditorPane` given the page URL, so it loads the page's
  remote images itself ([`HTMLDisplayer`][LTP2464]); activated links go to the desktop browser
  ([hyperlink listener][LTP127]). Author, contact and keywords come from the page's `<meta>` tags
  ([`getMetadataFromHTML`][LB3691]); a `<!--redirect:…-->` comment replaces the page path
  ([`getRedirectFromHTMLCode`][LB3670]).
- Opening a resource ([`processTargetSelection`][LB1822], [`openLibraryResource`][TF2894]): a target ending in
  `.pdf`, `.html` or `.htm`, and any resource of type URL, is handed to the desktop as it is
  ([desktop hand-off][LB1842-1851]); an `.xml` collection opens as a tab; `.trk`, `.trz` and `.zip` open as Tracker
  tabs through `TrackerIO.openFromLibrary`, a web archive being downloaded into the cache first
  ([`loadTRZ`][TIO2179]); videos open as a new tab; Data resources open in the Data Tool; EJS resources open the
  WebEJS site in the desktop browser. ComPADRE's `ServeFile.cfm` downloads are named by the record's
  `download_filename`. While a resource loads, the status line turns yellow and names it; Escape or a click on the
  line cancels. Opening an archive also unpacks its supplemental HTML, PDF and other documents to a temporary
  folder and opens them on the desktop ([supplemental files][TIO2302]).
- The Download button saves the target to a chosen file ([`doDownload`][LB2074]).
- Tracker opens a `LibraryCollection` file given to its own File ▸ Open in the browser ([`loadCollection`][TIO2449]),
  silently adds every local `.trz` or `.zip` experiment it opens to the Recent collection, at most 18
  ([`addToLibrary`][TIO954], [`TabLoader`][LB3410]), and reopens an exported archive and shows it in the browser
  ([`doOpenExportedAndUpdateLibrary`][TF3026]).

### Search

- The search field takes terms joined by ` AND ` and ` OR ` with parentheses; 6.3.5 applies mixed operators left to
  right ([`searchCollectionFor`][LB2814]). A term matches a resource whose name, type name or any metadata value
  contains it, ignoring case ([`searchResourceFor`][LB2892]). Results open in a "Search Results" tab with one node
  per query and ComPADRE hits first ([`searchFor`][LB2724]); a result's menu has Show Original
  ([`getPopup`][LTP1486]).
- Search runs over *search documents*: copies of collections, with their metadata, in the cache's `Search` folder.
  Saving a collection writes its search document ([`save`][LTP1629]), which is how the user's own collections
  become searchable. Targets are the web collections of every library, including the ones the user added, plus
  the documents in that folder; each can be switched off (`no_search_paths`) ([`loadSearchPathMap`][LB2544],
  [`chooseSearchTargets`][LB2601]).
- For every web path without a search document, the ComPADRE tree and the user's own web collections included
  ([`getAllPaths`][LIB258-275]), Tracker requests `https://opensourcephysics.github.io/resources/Search/<file>`,
  where `<file>` is derived from the last segment of the path alone, any query string included
  ([`loadSearchResourceMap`][LB2636], [`getSearchCacheFile`][RL884]). The code that would build
  those documents locally by loading every node in the background is switched off in 6.3.5 and at the tip
  ([`allowBackgroundNodeLoading`][RT591], [its use][LTP2176]), although the published help still says that
  collections must be opened and cached before they can be searched.
- The tip replaces the grammar with a reverse-Polish evaluator: `AND`, `OR`, `NOT`, `&`, `|`, `!`, parentheses and
  quoted phrases, `NOT` binding tighter than `AND`, and `AND` tighter than `OR`; a syntax error ends the search; the
  result node is named `'phrase' (N)` in lower case; the matcher also looks at a resource's display name
  ([`RPN`][TLB3629], [`searchAddResource`][TLB3557]).

### Cache

- The OSP cache is `<home>/AppData/Local/OSP/Cache` on Windows, `~/Library/Caches/OSP` on macOS and
  `~/.config/OSP/Cache` on Linux ([constants][RL101-105], [`getDefaultOSPCache`][RL758]). A URL maps to
  `osp-<host with dots as underscores>/<path>/<file name>`, without the query ([`getCacheFile`][RL904]).
- A cached file is used whenever it exists; nothing is revalidated ([`download`][RL1621]). Refresh on a root node
  deletes the collection's search document and reloads; on another node it deletes the cached page and thumbnail
  ([refresh button][LB1332]).
- The Library Manager's Cache tab lists the host folders with their sizes, clears one host or all, and moves the
  cache to another folder ([`refreshCacheTab`][LM733], [`clearOSPCache`][RL1240], [`setOSPCache`][RL696]). Tracker's
  Preferences dialog has the same controls ([cache panel][PD1237-1359]).

### Authoring and the Library Manager

- A local `.xml` collection that is writable can be edited (Open Editor): buttons Add Resource, Add Collection,
  Copy Node, Cut Node, Paste Node, Move Up, Move Down and Show Metadata, repeated in the node's menu; fields for
  Name, Type (a menu of resource types, [type menu][LTP896]), HTML File, Base URL and Resource, the last three with
  a file-chooser button ([choosers][LTP962]), then Author, Contact, Keywords and further name/value metadata. A
  field commits on Enter; its menu converts a path between relative and absolute ([`getPopup`][LTP1486],
  [`doMouseClick`][LTP1274]). Copy puts the node's XMLControl text on the system clipboard, adding the node's base
  path when the tab is not being edited and the target is relative, and Paste accepts clipboard text that parses
  as a library resource ([copy][LTP607], [paste][LTP635]). Cut is the only way to delete. Copy Node also works in
  read-only collections. The Recent tab's node menu has Remove.
- File ▸ New Collection (Ctrl+N) writes `temp_<n>.xml` in the OSP folder and asks for a name on the first save;
  Save (Ctrl+S), Save As… and the Save Edits/Discard Edits menu of the editor button; closing a changed tab asks
  Save/Don't save/Cancel ([`createNewCollection`][LB3079], [`save`][LB2441], [`saveAs`][LB2472],
  [`saveChanges`][LTP1652]).
- The Library Manager (Manage ▸ My Library…, Cache…, Search Targets…) has three tabs and a Close button:
  Collections (My Library's entries: Add, Remove, Move Up, Move Down, a name and a URL), Cache, and Search Targets
  (a check box per target, Select All, Select None, and Delete for a local search document, which removes that
  target) ([tabs][LM537-541], [`refreshSearchTab`][LM691], [`DeleteButton`][LM878]). An Imported Libraries tab
  exists in the code but is commented out in 6.3.5 and at the tip ([6.3.5][LM539], [tip][TLM395]);
  `Library.importLibrary` is reachable only from code, and `getCloneForExport` has no caller in the browser
  ([`getCloneForExport`][LIB320]). The resource strings for "Import Library" and "Export My Library…" remain. A
  tab's menu has Close and Add this to My Library ([tab menu][LB1432]).
- Help ▸ Library Browser Help… opens Tracker's help, then Message Log and About.
- Sharing, per the help: upload the resources, set the collection's base URL to the server folder, and give others
  the collection file or its URL.

### Network behavior

- `ResourceLoader` tests the connection when the class loads, by requesting a style sheet from
  `opensourcephysics.github.io` ([static block][RL174], [`WEB_CONNECTED_TEST_URL`][RT663]); a background
  request of the kind [#86](https://github.com/mgradwohl/MoTrack/issues/86) records. A failed test leads to an
  OK/Retry/"Don't show this again" dialog ([`showWebConnectionDialog`][RL1934]).
- Selecting a node requests its target to decide whether to show the URL in red
  ([`setCommandField`][LTP420], [`isURLAvailable`][RL1896]), and that request, Refresh on a root node, Add this to
  My Library and the manager's Add run on the event thread.
- Requests use Java's `URL` and `HttpURLConnection` defaults: no custom headers, redirects and certificates as the
  JVM decides. `ResourceLoader`'s download applies no size limit and no check of the content
  ([`download`][RL1621]); ComPADRE responses are parsed with the XML parser's defaults ([`load`][CP68-72]).
- A library that lists itself as a sub-library overflows the stack
  ([#300](https://github.com/mgradwohl/MoTrack/issues/300), [`addSubLibrary`][LIB115-130]).

## 2. Capabilities and where they live

Every row is a capability of Tracker 6.3.5 or of the upstream tip; the list was made by reading every menu item,
toolbar control, popup item and key binding of `LibraryBrowser`, `LibraryTreePanel` and `LibraryManager`. "Browser"
is MoTrack's Library Browser window, "Manager" its Library Manager dialog.

| Tracker command and location | MoTrack |
| --- | --- |
| Tracker: File ▸ Open ▸ Library Browser…, and the Open button's menu ([menu][TMB556], [toolbar][TTB844]) | File ▸ Library Browser… in the workspace window |
| Introduction page while no tab is open | The same, as local translated text |
| Tabs reopened from the last session | The same; a restored tab loads when it is first shown (open question 12) |
| Collections ▸ My Library, ComPADRE Library, Tracker Home Library, Shared Library, imported libraries | Collections menu, same groups and order |
| File ▸ Open… (Ctrl+O; file or folder); drop an `.xml` | File ▸ Open collection… (Ctrl+O) and File ▸ Open folder as collection… (native dialogs choose files or folders, not both); drop a collection file or a folder |
| File ▸ Open Recent | File ▸ Open recent |
| Toolbar URL field (Enter) and Open button | The same; Ctrl+L focuses the field |
| Tabs with the path as tool tip; File ▸ Close Tab, Close All Tabs; a tab's Close | The same, with close buttons on tabs and Ctrl+W |
| Tab menu ▸ Add this to My Library | The same, and Collections ▸ Add this collection to My Library |
| ComPADRE tab icon that expands or contracts the subject list | A "Main subjects only" toggle on the ComPADRE tab |
| Tree; description pane; metadata in the status line and tool tips | Tree and description pane; metadata in a details strip under the description and in tool tips |
| Description of a remote archive or video: thumbnail and in-archive page read from the remote file | Not read remotely: generated description, the collection's own page and thumbnail if it names them, and "Download to see the page and preview" (difference 13, open question 11) |
| Double-click, or Open, on an experiment, archive, video or image: opens in Tracker | Double-click, Enter or Open: download, verify, then open in a workspace tab |
| Open on a PDF, an HTML page or a URL resource: handed to the desktop | Handed to the desktop under the rule of §4 "Desktop hand-off" (difference 14) |
| Open on a collection target (`.xml`) | Opens as a browser tab |
| Data resources open in the Data Tool | Disabled with a reason until I4 provides the Data Tool |
| EJS resources open WebEJS in the desktop browser | An explicit "Open in WebEJS" action under the same hand-off rule; MoTrack does not open EJS models |
| Supplemental HTML, PDF and other documents of an opened archive shown on the desktop | Not part of I6: opening archives is the workspace's, and supporting documents are R21 (wave 2, C7, [#348](https://github.com/mgradwohl/MoTrack/issues/348)); no MoTrack issue names this behavior yet |
| Download button | Save a copy… |
| Search field (Enter); Search targets button | The same; Ctrl+F focuses the field |
| Search over OSP's collections, the user's own saved collections and collections added from other servers | The same targets; what is searched for each is in §7 |
| Search result ▸ Show Original | The same |
| A search that finds nothing: a beep and "Not found" shown in the search field for a second | "Not found" in the status bar and as the field's accessible description, no sound; a syntax error says where |
| Refresh button | Refresh (F5) |
| Status line that cancels on click or Escape | Status bar with progress and a Cancel button; Escape |
| "Unable to connect" dialog with Retry and Don't show this again | An offline banner with Retry; no modal dialog |
| Recent collection; its Remove | Collections ▸ My Library ▸ Recent; Remove |
| Tracker adds opened and exported local archives to Recent | The same, from the workspace (I6.18; export when I7 provides it) |
| Tracker opens a collection file in the browser | The same (I6.18) |
| File ▸ New Collection (Ctrl+N), Save (Ctrl+S), Save As… | The same |
| Open Editor / Close Editor with Save Edits and Discard Edits | Edit collection toggle; leaving with changes asks Save, Discard or Cancel |
| Editor buttons; node menu; Name, Type menu, HTML File, Base URL, Resource with file choosers; Author, Contact, Keywords, metadata pairs; Enter commits | The same, plus Delete, Undo and Redo |
| Field menu ▸ Set relative to base URL / Set to absolute | The same, as a button beside the field and in its menu |
| Tree node ▸ Copy Node in any collection | The same |
| File ▸ Exit (Ctrl+Q) and the window's close button: save prompt, then the window hides | File ▸ Close Library Browser and the close button: the same prompt for edited collections, then the window hides; Ctrl+Q stays the application's Quit, which asks the same question first |
| Manage ▸ My Library…, Cache…, Search Targets… (Library Manager tabs, Close) | Manager pages My Library, Storage and Search targets |
| Search Targets ▸ Delete on a local search document | Search targets ▸ Remove on a local collection that is no longer in My Library |
| Cache: per-host Clear, Clear Cache, Set Cache Directory; the same in Tracker's Preferences | Manager ▸ Storage; Preferences links there (I8) |
| Imported libraries (shown in the menu; adding and exporting not reachable in the interface) | Shown in the menu; Manager ▸ Imported libraries adds and removes them; File ▸ Export My Library… (open question 7) |
| Help ▸ Library Browser Help…, Message Log, About | Help ▸ Library Browser help; the log and About are the application's (I8) |
| Font size follows Tracker's font level | Follows the application's font setting (I8) |

**Deliberate differences**, for the user guide, each with its reason:

1. **Nothing remote is opened or fetched without a rule** (§4). Tracker follows every target and loads every image.
   Local, UNC, `file:` and `jar:` targets named by a document from the web need confirmation; a target that climbed
   out of its server (`../` past the host) is refused (#301).
2. **Descriptions are sanitized and cannot run or load arbitrary content** (§4).
3. **Opening a resource never edits a cache file.** Tracker opens downloads from its cache, where Clear Cache
   deletes them. MoTrack saves the download as a visible file first (§5).
4. **A separate cache** with verified, content-addressed files and a size budget; Tracker's cache is not read or
   written (§5, open question 1).
5. **No connection test, no request on selection of a target, no background requests.** Availability is learned
   from the request the user asked for. A Work offline switch stops all requests (#86).
6. **Certificate errors and insecure downgrades are refused**; plain `http:` needs consent per host (§4, open
   question 13).
7. **ComPADRE**: each record opens its own file (#213), a malformed record does not end the list (#266), and query
   parameters are percent-encoded (#301). The corrections are listed in a quiet note on the ComPADRE tab.
8. **Search** uses the upstream tip's grammar (U20), folds case without the user's locale, and reports a syntax
   error instead of finding nothing.
9. **Libraries** load with a visited set and bounds, so a library that lists itself is reported (#300); a library
   file's `cache` property is ignored (#301).
10. **Editing**: Delete, Undo and Redo exist; a new collection is untitled until saved instead of a `temp_<n>.xml`
    file; relative paths are computed on whole segments (#265); clearing a resource's target does not turn it into
    an HTML resource (§7).
11. **No timed "open?" question** after a second click; opening is double-click, Enter or the Open button.
12. **Status is never colour alone.** Tracker marks an unavailable URL red, a pending entry yellow and an
    inherited base path pale green; MoTrack adds an icon and text.
13. **A remote archive or video is not read to describe it.** Tracker downloads it to find a thumbnail and an
    in-archive page; MoTrack shows them after the user downloads the resource (open question 11).
14. **Only web addresses and local PDF or HTML files are handed to the desktop**, under the rule of §4. Tracker
    hands over any URL-type target, which can start any registered handler.
15. **Prebuilt search documents are requested only for collections on OSP's own host and for the built-in
    ComPADRE tree** (§7, open question 8, [#422](https://github.com/mgradwohl/MoTrack/issues/422)). Tracker asks
    the OSP host for a document named after every web collection the user has, whoever hosts it.

## 3. Architecture

| Layer | CMake target | Depends on | Contents |
| --- | --- | --- | --- |
| Model and pure rules | `motrack_library` (exists) | `motrack_osp`, the C++ standard library | L1, plus: the access policy over parsed, ASCII targets (§4), limits, the HTML sanitizer and the `<title>`, `<meta>` and redirect readers, the search grammar and its evaluation over a text predicate, content sniffing, the structural file-name rule, the live-collection builder over a directory listing supplied by the caller, node editing operations, and the clipboard text format. No Qt, no I/O, no Unicode tables. |
| Services | `motrack_library_service` (new) | `motrack_library`, Qt Core, Qt Network, `motrack_archive_members` (the archive rules), `motrack_archive` (libarchive and zlib) | The `Transport` interface and its Qt Network implementation; URL parsing; the cache store; a read-only archive reader of its own (below); the download manager; loaders that turn a URL or path into a model tree (collections, libraries with their sub-libraries, ComPADRE trees and records, folders); the search runner; the store for My Library, recent lists and settings. No Qt Gui or Widgets, and no link to `motrack_project`. |
| Interface | `motrack_library_ui` (new) | `motrack_library_service`, Qt Widgets, `motrack_media` | `LibraryBrowserWindow`, the tree model, the description view, the editor panel, `LibraryManagerDialog`, thumbnail decoding. It does not link `motrack_workspace`: opening a resource emits `openRequested(LibraryOpenRequest)` with a verified local path. |
| Integration | `motrack_workspace` (exists) | `motrack_library_ui` | A menu action, the connection from `openRequested` to `WorkspaceWindow::openFiles`, routing of collection files, feeding opened archives to Recent, and the close handshake (I6.18). |

The scientific model and the project data model do not change and gain no dependency. `motrack_library` stays free
of Qt so its rules run in the corpus probe and under fuzzing.

**Unicode.** `motrack_library` has ASCII case mapping only. Unicode normalization (NFC file names) and full case
folding (search) come from Qt Core in the service: the Qt-free search evaluator takes a text predicate, and the
Qt-free file-name rule checks structure on text the service has already normalized. Host names become ASCII
(punycode) through `QUrl` in the service before the Qt-free policy sees them.

**Archive reading.** The service needs three things from an archive, none of which exists outside
`motrack_project` today: a listing of member names and sizes; a bounded in-memory read of one member (the info
page, at most 1 MiB, or the thumbnail, at most 4 MiB); and verification of a download without unpacking it.
`LibraryArchiveReader` in the service provides them directly on libarchive:

- `list` reads headers only, with the workspace reader's settings (a seekable ZIP, UTF-8 header names, no
  `__MACOSX` handling), and applies its rules: the archive size, member count and declared expanded size; names
  that are not UTF-8, encrypted members, links and other non-regular entries, names that collide after
  normalization, and a name that is both a file and a folder reject the archive; a member whose name fails the predicate of `safeMember` is reported as
  unsafe and not used. The predicate refuses a name over 512 characters, a control or replacement character,
  any of `\ : * ? " < > |`, an empty segment, a segment ending in a dot or a space, and a reserved device name.
- `read` returns one safe member's bytes up to a caller's bound, reading to the member's end so its checksum is
  checked. `readDescriptionFile` adds one narrow exception, which keeps a Tracker behavior: three ComPADRE archives hold their `_info.html` only
  under an absolute member name, which Tracker's browser finds by file name
  ([format guide](native-format.md#unsafe-and-non-project-archive-members)). When no safe member matches,
  it returns the first unsafe-named member with that file name, and only for HTML files and pictures: the
  description's info page and thumbnail. The name is never used as a path, the bytes stay in memory under the same bounds,
  and the page goes through the sanitizer like any other.
- `verify` streams every member to its end without writing anything, counting real expanded bytes against the
  512 MiB bound, and reports whether a safe `.trk` member exists; an unsafe `.trk` name rejects the archive, and
  an AppleDouble `.trk` is not a project, as in the workspace.

The rules are one shared definition, `motrack_archive_members` ([`archive_members.hpp`](../src/archive_members.hpp)),
which `TrackerArchive` uses too: the member-name predicate, the form in which names are compared, the stored names that
Tracker reads ([#378](https://github.com/mgradwohl/MoTrack/issues/378)), the reader's settings and the bounds. It needs
only Qt Core and libarchive, so the library service does not link the project library. The first plan was to copy the
rules and to share them after B3 (I6.20). Since #378 they are too many to copy safely, so I6.20 came before I6.7.
Extracting a 500 MiB download to disk only to check it is still avoided. A test requires the same verdict from
`LibraryArchiveReader` and from `TrackerArchive::open` for one archive per rejected-name class, per archive-rejecting
condition and per bound. The workspace still applies its own rules when it opens the file, so the reader is an early
refusal, never the only check.

**Networking through Qt Network.** `QNetworkAccessManager` sits behind a small `Transport` interface (start a
request for a checked `http(s)` target, receive headers, body chunks and a result; abort). Reasons:

- The module is already in the pinned Qt SDK, so there is no new library to pin or build with vcpkg. The TLS
  backend is a separate question: the Windows SDK of this checkout has `Qt6Network` and the Schannel plugin;
  Qt's macOS and Linux packages were not inspected. The Linux backend is expected to be OpenSSL loaded at run
  time; if so, it is a deployment dependency with its own notice for staged builds. I6.5a starts by
  extending the prerequisite probe to prove the module and a working TLS backend on all three platforms and
  records what each staged build must carry (§12).
- It uses the platform's certificate store and proxy settings, which schools commonly configure.
- Redirects can be handled one hop at a time (`ManualRedirectPolicy`), cookies and credentials can be refused, and
  a reply can be aborted, which the policy in §4 needs.
- libcurl would add a dependency and a certificate bundle to maintain; FFmpeg's protocol layer is not built for
  document downloads; three native HTTP APIs would be three implementations to test.

The interface keeps Qt Network out of every test except the adapter's own, and lets a later change of transport
touch one file.

## 4. Security and privacy

A collection, a library file, a ComPADRE response, an HTML page and every downloaded file are untrusted input,
whether they came from the web, from a local file somebody e-mailed, or from the clipboard.

### Origins

Every target is judged with the origin of the content that named it, and content keeps its origin wherever its
bytes later live:

- **User**: the exact string the user typed into the URL field, chose in a file dialog or dropped, and the same
  string when it returns from Open recent or a restored tab. The three built-in addresses count as user strings.
  Nothing computed from fetched content is ever a user string.
- **Local document**: a file read from the local file system, Tracker's library file included, and a node pasted
  from the clipboard into a local collection. A local document may have been written by an attacker, so this
  column must be safe on its own.
- **Remote document**: anything fetched over `http(s)`, also when it is later read from the cache or from a file
  in the downloads folder whose source URL is recorded, when it is a member of a downloaded archive, and when it
  is the response to a built-in address. A copy on disk never becomes local or user content.
- **Redirect target**: the `Location` of a response. It is judged as content of the *redirecting* URL, a remote
  origin, whatever the origin of the first URL was.

**Where the origin is kept.** OSP's formats store recent entries, open tabs and library entries as plain strings,
so MoTrack's own library document carries a parallel property that records, for each such string, its origin and,
for a remote one, the URL of the document that named it. Entries imported from Tracker's library file are
local-document origin. An entry without a record gets the strictest origin, a remote document with no host of its
own, so a tab that was opened through a remote collection is never fetched as a user string after a restart. The
record of downloads (file, hash, source URL) is kept with the library data, not in the cache, so clearing the
cache does not change any file's origin; a file in the downloads folder without a record is treated the same
strict way. Where MoTrack cannot follow a file, as with Save a copy… to a folder the user chose or a download
the user moved, the file is a local document when it is next opened, and the local-document column is the
backstop.

### Access policy

`library::decideAccess(origin, target, purpose)` is a pure function returning allow, consent (per host), confirm
(per target, with a reason code) or refuse (with a reason code). The origin carries its kind, the naming
document's host and the class of the address that document was fetched from (public or private), which the
caller records at fetch time. The purpose is *browse* (automatic: collection documents, pages, images,
thumbnails) or *open* (the user asked for this target).

**One canonical form, computed before classification and never changed after it.** The service parses a URL with
`QUrl` in strict mode, lower-cases the scheme, converts the host to ASCII, and drops the fragment. A `file:` URL is
percent-decoded into the path it names and `jar:` is unwrapped to its archive path; backslashes become slashes as
L1 does; the Windows prefixes `\\?\` and `\\?\UNC\` are removed, as the workspace removes them
([opening from the desktop](workspace-sessions.md#opening-from-the-desktop)). L1's `resolvePathChecked` then
classifies that string. `decideAccess` returns a `CheckedTarget` holding it, and the transport and the file layer
accept nothing else and use the string as it is: no decoding, separator conversion, prefix removal or trimming
happens after classification, and **classification happens before any file-system call**, because merely testing
whether `\\server\share\x` exists starts an SMB session. A path with a `:` anywhere after a drive prefix is
refused, so a Windows alternate data stream such as `x.exe:y.html` is never a target. The fixtures include
`%5C%5Chost%5Cshare`, `file:////host/share`, `\\?\UNC\host\share`, mixed separators, short (8.3) names, trailing
dots and spaces, and stream names.

| Target, as classified | User | Local document | Remote document | Redirect target |
| --- | --- | --- | --- | --- |
| `https:`, public host | browse, open | browse, open | browse, open | follow |
| `http:`, public host | upgrade to `https:`; plain `http:` after consent for that host | the same | the same, and never when the document itself came over `https:` | never from `https:`; from `http:` only to a host with consent |
| Private host (list below) | browse, open | consent for that host | only when the document was itself fetched from a private address, and then only its own host; otherwise refuse | only the redirecting host itself, under the same condition |
| Local relative or absolute path | browse, open | browse, open | browse: never; open: confirm, showing the resolved path | never |
| UNC share, `file://host/…` | browse, open | browse: never; open: confirm | browse: never; open: confirm, default Cancel | never |
| A result that left its origin without a new one (`../` past the host) | not applicable | refuse | refuse | never |
| Device paths (`\\.\`), reserved device names, FIFOs, sockets and devices | refuse | refuse | refuse | never |
| Any other scheme (`ftp:`, `smb:`, `qrc:`, `data:`, `mailto:`, `javascript:`, custom schemes) | refuse | refuse | refuse | never |
| A URL with user information (`user:password@`) | refuse, asking to remove it | refuse | refuse | never |

**As implemented in I6.1.** These points describe the code where it is more exact or stricter than the text above;
they are not decisions of the maintainer. The [guide](library-collections.md#access-policy) has the rules in full.

- **Order.** A reference is joined to its base first, by L1's rule and on the text as written. The canonical form is
  then built from the result and classified.
- **Archive members.** The first `!/` of the canonical form ends the name of an archive, as in L1. The whole target,
  the archive part and the member's name are each checked, and `CheckedTarget::location()` is what is opened or
  fetched. The archive part must name a file. The member's name must be safe by the archive rules of "Starting
  point", except their length limit, and cannot hold a second `!/`.
- **Place.** A target that is joined to its base must stay with the base's scheme, host and port, its server, its
  drive (whose root and current directory are two places) or the root, and in its archive. Otherwise it has left
  its origin.
- **References.** A reference that a document from the web makes without its base is refused. So is a path from the
  web that is not absolute.
- **Private hosts.** A document that came over `https:` cannot name its own private host over `http:`, and neither
  can a redirect. `::`, the IPv6 spelling of `0.0.0.0`, is private too.
- **For I6.5a.** Open or fetch `location()`, never `text()`. Parse it with `QUrl` in strict mode, and make no request
  unless `QUrl` reads the target's `scheme()`, `host()` and `port()`. This was measured on Windows with Qt 6.8.3, for
  a list of host forms only: `QUrl` read the same hosts as the policy. It gave an IPv6 host without brackets, kept
  its zone, and wrote `::7f00:1` as `::127.0.0.1`, so IPv6 hosts have to be compared as addresses. It refused labels
  that start or end with `-`, as the policy does.
- **Paths and queries in I6.5a.** Measured the same way for every escape from `%00` to `%FF`, with digits of
  either case, and for every character that a canonical form keeps as it is, in a path and in a query; I6.1's
  tests repeat the measurement. `QUrl` differs from `location()` in two things only. It decodes the escape of an
  unreserved character (a letter, a digit, `-`, `.`, `_` or `~`), and it writes the digits of any other escape in
  upper case. It keeps empty, `.` and `..` segments, also those that it decodes. I6.5a has to apply these two
  changes to `location()`, compare the result with the path and query of its `QUrl`, and make no request if they
  differ. It may not use a `QUrl` function that removes segments. What is sent on the wire, after `QUrl`, has not
  been measured: I6.5a's adapter tests have to compare it too.
- **Documents in I6.5a.** A document's base path comes from its final URL, like its origin. The transport resolves
  a `Location` by RFC 3986 and then uses `redirectLocation`.

**As implemented and measured in I6.5a and I6.5b.** Qt 6.8.3 on Windows, with Schannel, against servers on the loopback
interface (`tests/library_service/`); CI runs the same tests on macOS and Linux. HTTP/2 was not measured: no test
server speaks it.

- **Layers.** `QtTransport` makes one request for a `CheckedTarget` on its own I/O thread; `Fetcher` wraps any
  transport and decides redirects with `decideAccess`, the status, the size bound and the length rules. The
  receiver sees only the last response and its `finalTarget`. Tests of everything above the adapter use the scripted
  `tests/fake_transport.hpp`.
- **The URL check** is `requestUrl`: the target's `location()` read by `QUrl` in strict mode, with the scheme, host,
  port, path and query compared as the two points above require. An archive member is never part of a request.
- **On the wire** a path reaches the server as `QUrl` writes it, with one more change: Qt's HTTP layer removes `.`
  and `..` segments (RFC 3986 §5.2.4), also those that `QUrl` decoded from `%2E`; empty segments stay. That cannot
  change the scheme, host or port that the policy checked, and the target recorded is the checked one. The tests
  assert the exact request target for escapes of either case, non-ASCII bytes, and empty and dot segments.
- **Headers.** A request carries exactly `Host`, `Connection`, `Accept-Encoding`, `Accept-Language: *` and
  `User-Agent: MoTrack/<version>`, and `Accept-Encoding: identity` for a download. Telling Qt to skip its cache would
  add `Cache-Control` and `Pragma`; the manager has no cache, so nothing is stored either way.
- **Credentials.** Without `QNetworkRequest::AuthenticationReuseAttribute` set to `Manual`, Qt answered an `NTLM` or
  `Negotiate` challenge by itself: it sent an NTLM negotiate message from the signed-in session, repeatedly (over 60
  requests in 3 seconds against a server that kept answering 401). With it, a server or a proxy that asks with
  `NTLM`, `Negotiate`, `Basic` or `Digest` gets one request and no `Authorization` or `Proxy-Authorization` header,
  and the transfer ends with `Authentication` or `Proxy`. The tests fail if the attribute is removed.
- **Redirects.** The adapter resolves a `Location` with `QUrl::resolved` and ends the transfer with `RedirectNotWeb`
  when the result is not http(s), and with `Protocol` when the `Location` is not a URL (a UNC path); `Fetcher` then
  decides the rest, with the redirecting response's origin and fetch-time class. A scheme the policy does not know,
  such as `data:`, is refused as `UnsupportedScheme` before the redirect rule.
- **Pinning (I6.5b).** For a host name, the transport resolves the name itself and judges every address with
  `library::decideResolvedAddress`: a private address of a name that is public as spelled is the row "Private host"
  (allowed for the user, after the user's consent for a local document, and for content from the web only from a
  private address and for its own host). A request carries its origin for this; without one it is the strictest. A
  refusal happens before any connection, and a local document's refusal names the consent that would allow it. The
  request then goes to the first checked address, with the name in `Host`, in the certificate check
  (`setPeerVerifyName`) and, measured with Schannel, in server name indication: a certificate for `pinned.test` was
  accepted at 127.0.0.1 for that name and refused for another name at the same address. When a connection fails before
  the request is sent, the next address is tried; an error after more than one address lists each address, how it
  ended and when ("addresses tried: [::1]: ConnectionRefusedError (2 ms); 127.0.0.1: timed out (7500 ms)"). The response's fetch-time class is the class of the address
  connected to. Two limits: a pinned request does not use HTTP/2, because its `:authority` would name the address
  and no test server speaks HTTP/2; and when a proxy applies to the URL, the proxy resolves the name, MoTrack
  resolves nothing, and the class comes from the host's spelling, as before. Only an HTTP or SOCKS5 proxy counts. The
  system's configuration is asked about the URL with the name; Qt asks it again about the pinned URL with the address,
  and a configuration (such as a PAC script) that answers differently for the two sends the pinned request through a
  proxy, which then connects to the checked address. An address or a listed private name is
  not resolved for the decision, since its spelling decided already; a name such as `localhost` is resolved and
  pinned all the same.
- **TLS** is TLS 1.2 or later with the platform's store; no certificate error is ignored. A loopback server with a
  committed throwaway certificate (`tests/fixtures/library-service/`, issued by a test CA whose key was discarded) is
  refused, accepted when the test trusts the CA, and refused again for another host name. The error carries the host and Qt's description of each certificate error.
- **Time.** MoTrack's own timers, not Qt's transfer timeout: 15 s until the request is sent, which covers the name
  lookup, the TLS handshake and every address tried (each address left gets an equal share of the time left), then
  30 s without a byte. A lookup that is cancelled or runs out of time is aborted.
- **Proxies get no sign-in.** Qt's tunnel for `https:` through an HTTP proxy answers an NTLM or Negotiate challenge
  itself, before any authentication signal, and with no proxy user it signs in as the Windows session: measured, its
  tokens carried the computer's and the domain's names. MoTrack gives every proxy the user name `motrack` with an empty
  password, so Qt signs in as that instead; a test drives NTLM, Negotiate and Basic through the tunnel and finds no user,
  computer or domain name in any `Proxy-Authorization`. Two effects remain: the proxy sees the placeholder, and a proxy
  that answers Negotiate and closes each connection gets a new attempt on every connection until the connect deadline,
  because Qt starts that method over per connection. Linux's Qt is built without Kerberos, so it offers no Negotiate.
- **Ending.** Destroying the transport ends every transfer with `Cancelled`, also one whose start was still queued to
  the transport's thread, so each receiver gets its one `finished`.
- **Proxy.** The system's configuration, asked for each request; Qt's process-wide setting is not changed.

Further rules:

- **Private hosts** are `localhost` and `*.localhost`, `*.local`, a trailing-dot form of any of these, IPv4 in
  `127/8`, `10/8`, `172.16/12`, `192.168/16`, `169.254/16`, `100.64/10` (carrier-grade NAT) and `0.0.0.0` in every
  notation the connection layer accepts (dotted, decimal, hexadecimal, octal, shortened), and IPv6 `::/96` (`::1`,
  `::` and the deprecated IPv4-compatible `::a.b.c.d`), `fe80::/10`, `fec0::/10`, `fc00::/7`, NAT64's `64:ff9b::/96`
  and `64:ff9b:1::/48` whatever address they embed, and IPv4-mapped forms of the IPv4 ranges. I6.1 tests these literal forms. "Its own host" is decided by the address
  the document was fetched from, not by its name: a host that answered from a public address and later resolves
  to a private one does not qualify, which matters for a plain-`http:` host the user consented to. A public name
  that *resolves* to a private address is the other half: I6.5b resolves names itself, applies the rule to every
  address returned, and connects to the address it checked while keeping the name for `Host` and certificate
  verification (`QNetworkRequest::setPeerVerifyName`); see "As implemented and measured in I6.5a and I6.5b" below for its
  limits under HTTP/2 and behind a proxy.
- **Redirects** are followed by MoTrack, not by the transport, at most five. A target must be `http:` or `https:`;
  every other cell of the last column is "never", including for a URL the user typed. The final URL is recorded
  and shown for a download.
- **The adapter refuses by itself.** `QNetworkAccessManager` also serves local files, `qrc:` and `data:`
  ([Qt source][QM1218-1231]). The Qt adapter therefore rejects, before creating a request, every URL whose scheme
  is not `http` or `https`, and every `Location` likewise, so a mistake in the policy call cannot become a file
  read.
- **A local target is a regular file.** After the policy allows or the user confirms a local path, the file is
  opened and checked on the open handle; a FIFO, socket or device is refused. A folder is accepted only as a live
  collection the user chose.
- **TLS**: TLS 1.2 or later, the platform's certificate store, and no way to continue past a certificate error
  (open question 13). The message names the host and the error.
- **Credentials**: no cookies are stored or sent, and an authentication challenge from a server fails the request
  without a prompt. The system proxy is used. MoTrack does not ask for or store proxy passwords; whether Qt
  answers a proxy's or a server's NTLM or Negotiate challenge with the signed-in user's credentials is established
  in I6.5a with a test server, and a server must get none (§12).
- **Logging.** The diagnostics log records, per request, the time, purpose, scheme, ASCII host, result code and
  byte counts. It does not record query strings, local paths or the user's library entries unless the user turns
  on verbose library logging, which says what it adds. User information in a URL is never stored, shown or logged.
- **Work offline** (a checkable item in the browser, remembered): no request leaves the process; everything cached
  or downloaded still works.

### What a request carries

Qt adds headers of its own unless the request sets them: `Connection: Keep-Alive`, an `Accept-Encoding` with the
codings it can decode, an `Accept-Language` built from the system locale, `User-Agent: Mozilla/5.0` and `Host`
([Qt source][QH227-308]). MoTrack sets every one that would say something about the user:

| Header | Value |
| --- | --- |
| `User-Agent` | `MoTrack/<version>` |
| `Accept-Language` | `*`, fixed, so the system locale is not sent |
| `Accept-Encoding` | `identity` for downloads; Qt's own value for documents and pages, which Qt then decodes |
| `Host`, `Connection` | Qt's |
| Cookies, `Referer`, `Authorization`, cache validators | never |

- **Compression.** For documents and pages the limits and the SHA-256 apply to the decoded bytes, `Content-Length`
  is not compared when a content coding was applied, and MoTrack's own count of decoded bytes is the limit. Qt's
  decompression threshold is not a cap: it is the decoded size (10 MiB by default) above which Qt starts
  checking the compression ratio and fails a reply that exceeds it ([Qt source][QR1013-1028]); it stays at its
  default as a second check. The tests include a compression bomb. A download asks for
  `identity`, so its `Content-Length` is the file's length; a coded answer to that request is an error.
- **No validators.** `If-None-Match` and `If-Modified-Since` send back a value the server chose on an earlier
  visit, which can identify the user. MoTrack sends neither: a refresh is a full request, which documents of at
  most 16 MiB fetched at most once a day afford, and downloaded resources are not re-requested at all.
- **What identifies the user to a server** is therefore the IP address (or the proxy's), the MoTrack version and
  the timing of requests. I6.5a's exit asserts the exact header set on the wire.
- **Destinations** when the user opens the browser with the defaults: `opensourcephysics.github.io` (library lists,
  the OSP collections, prebuilt search documents for those collections and for the ComPADRE tree) and
  `www.compadre.org` (tree, records,
  thumbnails, downloads), then whatever hosts the opened collections name. The user guide lists them. MoTrack makes
  no request at startup, no connectivity probe and no request for a node's target when the node is merely
  selected; selecting a node fetches only its description page and declared thumbnail under the rules below.

### Description HTML

The description view is a `QTextBrowser`, which renders a subset of HTML 4 and CSS and has no script engine, plug-in
loader or form submission. On top of that:

- `library::sanitizeHtml` (Qt-free, run on the library pool) parses the page with a tolerant tokenizer under
  bounds on bytes, nesting, elements and table cells, and emits only an allowlist: headings, paragraphs, line
  breaks, lists, emphasis, block quotes, preformatted text, tables, horizontal rules, `a[href]`,
  `img[src, alt, width, height]` with the sizes clamped, `dir` and `lang`. Scripts, styles, frames, objects, forms,
  `base`, `link`, `meta` refresh, event attributes and every URL that is not `http:` or `https:` are dropped. L1
  already escapes the ComPADRE fields it inserts; the record's own description goes through the sanitizer.
- `QTextDocument` lays the sanitized page out on the GUI thread. The element and cell bounds are chosen in I6.14
  from a measured layout time on the CI runners; a page beyond them is shown as plain text with a note.
- **Images** are PNG, JPEG and GIF only, recognized by signature and decoded with that explicit `QImageReader`
  format on the pool, after `size()` passes the pixel bound; SVG and every other plug-in format are never decoded.
  The view's `loadResource` returns only images the service already fetched under the policy; nothing loads
  implicitly. An image is fetched when the page came over `http(s)` and the image has the same scheme, host and
  port as the page or the collection. Other images show a placeholder with a "Load images from *host*" action
  (open question 4). A page read from a local file, or from inside an archive, loads images that lie beside it
  and no remote ones.
- Links never navigate the view. A link shows its full URL, with the host in ASCII, in the status bar on focus or
  hover; activating it follows the desktop hand-off rule below; any link that is not `http(s)` is inert and says
  why.
- A page's `<meta>` metadata and `<title>` are read as text. A `<!--redirect:…-->` path is an ordinary target with
  the page's origin.

**As implemented in I6.2.** Where the code is more exact than the text above; not decisions of the maintainer
except where marked. The [guide](library-collections.md#description-html) has the rules in full.

- **References.** A link or image keeps an `http:` or `https:` URL or a reference without a scheme, which can be
  relative; every other scheme is dropped. The sanitizer lists what it kept and decides no access: the service
  and the view pass each target through `decideAccess` when they fetch or hand it off (maintainer's choice,
  2026-12-11).
- **Elements.** Elements outside the allowlist lose their tags and keep their text, except the dangerous ones,
  which lose their content too. Sectioning elements such as `center`, `section` and `form` become `div`, and
  `td`, `th` and `colspan`/`rowspan` are kept, with the spans clamped as HTML clamps them. The cell bound counts the
  grid that Qt's importer lays out for each table: its rows times its widest row, with cells placed after the columns that row spans cover.
- **Bounds.** The element and cell counts are provisional (`limits.hpp`), to be fixed by I6.14 (maintainer's choice).
  A page over any bound, bytes included, comes back as its text alone, one paragraph per block.
- **Page readers.** They read HTML, not Tracker's fixed spellings (maintainer's choice). On every page that
  Tracker reads correctly they give its result, with references decoded; the differences are listed in
  `html.hpp` and recorded as [MoTrack #510](https://github.com/mgradwohl/MoTrack/issues/510),
  upstream [osp#72](https://github.com/OpenSourcePhysics/osp/issues/72).

**As implemented in I6.4.** Where the code is more exact than the text above; not decisions of the maintainer.
The [guide](library-collections.md#downloads) has the rules in full.

- **Kinds.** Movies are the containers the movie reader allows (its FFmpeg format list, less audio), pictures are
  PNG, JPEG, GIF and BMP, and XMLControl text is read up to its root's `class` within the first 4 KiB. An XHTML
  page after an XML declaration is HTML. A ZIP is only a ZIP until the archive reader verifies it (I6.7).
- **Names.** Besides the rules above, the characters Windows does not allow in names become `_`, invisible direction
  and zero-width characters are removed, leading dots are removed, and a name also has at most 255 bytes of UTF-8,
  the limit of Linux file systems. A name keeps its own extension when it is another spelling of the content's (`.jpeg`, `.mov`),
  and a base that Windows reads as a device gets a leading `_`.
- **ComPADRE.** "Percent-encoded" means every byte a URL query does not allow, and a `%` without two hexadecimal
  digits. L1 already turns `&` and `?` inside a tree value into `_`, so the change visible on today's tree is that
  a space (`%20` in the response, decoded by L1) is sent as `%20` again.

### Desktop hand-off

Handing something to the operating system starts whatever program is registered for it, so MoTrack hands over
only two things, through `QDesktopServices::openUrl`:

- **A web address**: an `http:` or `https:` URL that the policy allows, for a URL-type resource, a remote PDF or
  HTML target, an EJS resource's WebEJS address, or a link in a description. Unless the user typed the address,
  MoTrack first shows the full URL with the host in ASCII and asks; the answer can be remembered for that host
  until the browser closes (open question 14). The file is not downloaded by MoTrack.
- **A local document**: a local file whose content MoTrack has sniffed as PDF or HTML and whose name ends in
  `.pdf`, `.htm` or `.html`, when the policy allows the path. Exactly the checked path is handed over. A file the
  user named, or one inside a folder the user opened as a live collection, opens without a question; a file named
  by a local document opens after a question that names the file and the program class ("your PDF viewer", "your
  web browser"); a file named by a remote document opens after its confirmation if it is a PDF, and is not handed
  over if it is HTML, because a script in it would run in the browser from a local address (open question 15).

Nothing else is handed over: no other scheme, no other file type, no folder, no UNC path that was not confirmed.
A URL-type resource whose target is not a web address is shown as text with the reason. The network mark of
"Downloads and archives" covers only files MoTrack saved, on Windows and macOS.

### Limits

Initial values; each implementing slice fixes them with tests at the boundary. The last row describes the bound
that I6.1 implements; it is not a decision of the maintainer.

| Input | Bound |
| --- | --- |
| Collection, library or ComPADRE document | 16 MiB decoded, inside `osp::ParseLimits`; 50,000 resources |
| HTML page | 1 MiB decoded; 64 levels of nesting; element and table-cell counts fixed in I6.14 |
| Image or thumbnail | 4 MiB; 4096 × 4096 pixels; 32 images and 16 MiB per page |
| Archive download (`.trz`, `.zip`) | 544 MiB, 4096 members and 512 MiB expanded, the workspace's values |
| Other media download | 2 GiB; confirmation above 256 MiB or when the size is unknown |
| Redirects | 5 |
| Sub-libraries and imports | Depth 8 and 256 documents, as tabsets; each document once (#300) |
| Connections | 4, at most 2 per host |
| Time | 15 s to connect; 30 s without a byte |
| Folder scan for a live collection | Depth 16; 20,000 entries; links out of the folder are not followed |
| Search | 5,000 results shown; the rest counted |
| Target: the reference, its base, the two joined, or the canonical form | 8 KiB of UTF-8 (I6.1's own bound) |

A download is also refused when the destination volume lacks the declared size plus a margin.

### Downloads and archives

- The body streams to `<destination>.part` while a SHA-256 is computed; the destination appears only by renaming
  the verified file, and an existing file is never replaced. Cancel, an error, a size mismatch against
  `Content-Length` or a bound deletes the part file.
- The content decides what the file is (#92): a ZIP signature is checked with `LibraryArchiveReader::verify` (§3)
  and must hold a safe `.trk` to be an experiment; XMLControl text is classified by its root class (experiment,
  tabset, collection, library); movies, images, PDF and HTML are recognized by signature. The declared type,
  `download_filename`, `Content-Disposition`, the URL suffix and ComPADRE's `TrackerSet` hint choose the icon
  before the download and the base of the file name after it, never the handling.
- File names are made by MoTrack: the base name only, NFC, without control characters, path separators, trailing
  dots or spaces or reserved device names, at most 150 characters. The extension is the sniffed kind's. For Save a
  copy… of content MoTrack does not recognize, the name keeps its own extension only when that is on a list of
  inert types (`.txt`, `.csv`, `.xml`, `.pdf`, image and movie containers and the Tracker types); otherwise
  `.download` is appended, so a download never arrives as a program, script or shortcut. Nothing from the network
  chooses a directory.
- A file saved from the network is marked as such where the system has a mark: the zone identifier on Windows and
  the quarantine attribute on macOS. MoTrack's own opening of the file does not depend on the mark.
- Content that matches no supported kind is not opened.
- MoTrack does not unpack archives to describe them. A page or thumbnail inside a local or downloaded archive is
  read into memory with `LibraryArchiveReader::read`.
- There is no publisher checksum or signature to verify against; integrity is TLS, the declared length and the
  structural checks above. The recorded SHA-256 detects later changes to the local file.

### What is written, and where

| Data | Location | Removed by |
| --- | --- | --- |
| Browse cache: collection and library documents, ComPADRE responses, pages, images, thumbnails, prebuilt search documents | `QStandardPaths::CacheLocation` + `/library` | Manager ▸ Storage (per host or all); the size budget |
| Opened or saved resources | The downloads folder, by default `MoTrack/Library` in the user's Documents folder (open question 3), or the file the user chose | The user; Manager ▸ Storage ▸ Delete unmodified downloads |
| My Library, My Collection, Recent, search targets, open tabs, with the origin of each entry | `QStandardPaths::AppDataLocation` + `/library`, as OSP documents | The user, in the Manager |
| The record of downloads (file, hash, source URL) and the metadata read from local pages for search | `QStandardPaths::AppDataLocation` + `/library` | With the download it describes; Manager ▸ Storage |
| Window state, Work offline, per-host consents | The application's settings | Preferences (I8) |

Nothing is written into Tracker's OSP folder (§1) or its cache unless the user opens and saves a collection file
that lives there.

## 5. Cache and downloads

**A separate cache.** MoTrack does not read or write Tracker's OSP cache:

- Tracker's mapping from URL to file loses the query and turns dots into underscores, so different URLs can share
  a file, and it uses whatever file is at that path without any check. Reading it would import that trust; writing
  it would let MoTrack's files be picked up by Tracker under the same weak mapping.
- Tracker clears, moves and rewrites the cache without locking, and a `Library` file can point it elsewhere.
- MoTrack needs hashes, sizes and access times per entry, which that layout cannot hold.

**Layout.** Bodies are stored once by content, `objects/<first two hex digits>/<SHA-256>`, written to a temporary
name and renamed. `index.json` maps each normalized URL to its final URL, fetch time, length, SHA-256, kind and last
use; it is rewritten atomically (`QSaveFile`) under a `QLockFile`, so two MoTrack processes can share the cache.
The normalized URL is the scheme, ASCII host, port when it is not the default, path and query; the fragment is
dropped and user information never reaches it. No file name in the cache comes from the network. A missing or
corrupt index empties the cache; a body whose hash does not match is dropped. The index also records the class of
the address that answered, so cached content keeps its remote origin (§4), and the response's `Content-Type`, which
may be the only place that names a page's charset. Every operation takes the lock and reads
the index again; when another process holds the lock for 5 s, the cache is not used for that request, and the next
ones do not wait until it is free; clearing and the usage always wait. A lock is abandoned when its process is gone, or after 5 minutes, since the file of
a crashed process or of another computer may not tell. The body is written before the index and unused bodies are deleted after it, so
an interrupted write leaves at most an unused file, which the next start removes.

**Freshness.** A cached document younger than a day is used without a request. An older one is fetched again when
online; if the request fails, the cached copy is shown with the date it was saved. Refresh fetches now. Offline,
cached documents open and a banner says the browser is offline, with Retry; there is no modal connection dialog.

**Budget.** The browse cache has a size budget (1 GiB by default) enforced by least-recent use after each write.
It counts each body once. The last use is recorded to the minute, and the entry just written always stays; a body
larger than the whole budget is not cached. The index is bounded too (20,000 URLs, 16 MiB of their text), in the same
order of use, because every operation reads it. An entry whose last use lies more than a day in the future, so
from a wrong clock, goes first.

**Opening a resource** (open question 3): a local file opens where it is. A remote resource is downloaded into the
downloads folder under a collision-free name, verified, recorded in the index with its hash and source URL, and
only then handed to the workspace, as camera capture does with a recording. Opening the same resource again reuses
the file while its hash is unchanged, so it also opens offline; if the user has since saved changes into it,
MoTrack leaves that file alone and downloads a fresh copy beside it. Edits therefore never live in a place that
cache management deletes, and the workspace needs no notion of a remote source.

**Save a copy…** downloads to a file the user chooses, with the same checks, and opens nothing.

## 6. Threading and lifetime

`LibraryService` is a `QObject` on the GUI thread with an asynchronous interface: each call returns a `RequestId`
and the result arrives by a queued signal carrying it. It owns one I/O thread (the `Transport`, the cache index and
transfer state live there) and one two-thread pool for CPU and file work. It does not use the workspace's pools,
so library work cannot delay decoding, tracking or saving, and I6 needs no change to `WorkspaceServices`.

| Work | Thread | Cancellation and stale results |
| --- | --- | --- |
| Name resolution, requests, redirects, streaming to a part file, hashing | Library I/O thread | Aborting the reply; the part file is deleted. The result carries the `RequestId`. |
| Parsing collections, libraries and ComPADRE responses; loading sub-libraries; sanitizing HTML; sniffing and verifying downloads; reading archive members; scanning a folder; searching | Library pool | A shared cancel flag, checked between documents, between nodes and at least every 64 KiB of input. |
| Decoding images and movie thumbnails | Library pool, in `motrack_library_ui` | The same flag; a result for a node that no longer shows is dropped. |
| Saving a collection or the library | Library pool, from an immutable snapshot | Not cancelled once started; the save is short and atomic. |
| The tree model, the description view and its layout, editing, the Manager, prompts | GUI | Synchronous; layout is bounded by §4's limits. |

- **Identity.** A tab has a `TabId` and a load generation; a node has a key assigned by the tree model, never a
  row number or pointer. Every request records the tab, generation and node it is for. A result is applied only
  when all three still match: closing a tab, reloading it, removing the node or starting another navigation makes
  the earlier result stale, and it is dropped without touching the model. A newer request for the same tab and
  purpose cancels the older one; finishing an old request cannot cancel its successor.
- **Values across threads** are immutable: byte arrays, plain structs and `shared_ptr<const Resource>` trees. The
  editable tree of a tab lives on the GUI thread; a save takes a copy.
- **Ownership.** The application owns the service through a `shared_ptr`; the browser window holds it too, and
  the Manager is a child of the browser window. Workers hold no pointer to a widget, model or window.
- **Closing the browser window** first asks about each edited collection (Save, Discard, Cancel; Cancel keeps the
  window open), then records the open tabs, hides the window, cancels browse requests and keeps a download that
  is opening a resource; the status of that transfer returns when the window is shown again. A finished download
  opens in the workspace only if its request was not cancelled. Quitting the application asks the same question
  before any window closes.
- **Shutdown.** The service's destructor sets the cancel flag, aborts every reply on the I/O thread, deletes part
  files, stops the thread and waits for the pool. A file-system call blocked by an unresponsive share cannot be
  interrupted, as the workspace guide already notes for file checks; the policy keeps such paths to the user's own
  choices and to confirmed opens.
- **Errors** are values with a code and its parameters, translated in the interface: offline, refused by policy
  (with the rule), DNS, connection, TLS, HTTP status, proxy, timeout, too large, not enough space, not the expected
  content, malformed document (with L1's property path), cancelled. They appear in the status bar and in the
  description pane of the affected node, with Retry where retrying can help. A failed refresh never replaces a
  loaded collection; a failed download never leaves a destination file.

## 7. Compatibility

- **Collection and resource files.** MoTrack reads and writes `LibraryCollection` and `LibraryResource` documents
  through L1: an unedited document is saved byte for byte, an edited one keeps every property MoTrack does not
  model, and a new one equals what OSP's `XMLControlElement` writes. `resources` is written as an array, which
  Tracker 6.3.5 and the tip both read; an ArrayList is read as on the tip. New files use the encoding and line
  endings of the [text policy](../CONTRIBUTING.md#tracker-compatibility-exceptions). Before replacing a file,
  MoTrack checks that it is still the file it loaded (identity and hash) and asks before overwriting a changed one.
- **Library files.** MoTrack keeps its own `Library` document in OSP's format (open question 2). On first use it
  looks for Tracker's `my_library.xml` in every folder Tracker's rule of §1 can choose, in that order:
  `<home>/My Documents/OSP` (Windows) or `<home>/Documents/OSP`; `%LOCALAPPDATA%\OSP`,
  `~/Library/Application Support/OSP` or `~/.config/OSP`; then `<home>` itself, where `<home>` is the profile or
  home directory, not `QStandardPaths::DocumentsLocation`. It also looks in `OSP` under the Documents location when
  that is a different folder, because a redirected Documents folder may hold an older copy. Every file found is
  listed with its folder and date, and the user chooses one, another file (Tracker may run from a JAR folder
  MoTrack cannot know) or none. The import takes the collection entries and names, the imported and sub-library
  paths and the search exclusions; never `cache`; and it lists Tracker's `open_tabs` under Open recent instead of
  opening them. Collection files are referenced where they are, so "My Collection" stays one file that both
  applications edit. Export My Library… writes a `Library` document with the collection paths, their names and
  the library's name, which is what OSP's `getCloneForExport` keeps.
- **Open tabs** are saved in MoTrack's library document as `open_tabs`, as Tracker saves them, and restored when the
  browser opens: each tab appears with its saved title, and its collection is loaded when the tab is first shown
  (open question 12).
- **Clipboard.** Copy Node writes the node's XMLControl text as plain text, as Tracker does, including the base
  path Tracker adds when the node is copied from a collection that is not being edited and its target is relative,
  so a node copied from a remote collection still resolves after pasting, in either application. Paste parses
  clipboard text with L1's loader under the limits.
- **Paths.** Targets, HTML paths and base paths resolve with L1's `resolvedPath` rules, including archive members
  (`archive!/member`) and the fallback to the collection's own folder; the access policy decides only whether the
  result may be used. Set relative uses L1's `relativePath` (whole segments, #265).
- **The type of a resource.** OSP derives a type from the target when a target is set and classifies an empty
  target as HTML. MoTrack's editor proposes a type from the target only while the user has not chosen one, and
  leaves the type alone when the target is cleared; L1 writes the explicit type, so Tracker loads the same value.
- **ComPADRE.** The tree and record queries are L1's constants, the tip's unchanged
  `osp_tracker.cfm` endpoints, with `&OSPPrimary=Subject` toggled as Tracker does. Subject parameters are
  percent-encoded; a parameter that is already valid is sent unchanged, so existing queries are byte-identical.
  Records use `ComPadreMode::MoTrack`; `Tracker635` remains for the oracle.
- **Search.** The tip's grammar is the baseline (the plan tracks upstream; U20), including the tip's match on the
  display name. 6.3.5's left-to-right reading of mixed `AND` and `OR` is not reproduced; the user guide gives the
  precedence. Matching is Tracker's: a case-insensitive substring of the name, the type name or a metadata value.
  A result lists each matching record once, a matching collection contributes its records once, and the count
  in the result's name is the number of distinct records ([#418](https://github.com/mgradwohl/MoTrack/issues/418)). What is searched for each
  target:

  | Target | Searched data |
  | --- | --- |
  | A local collection in My Library, My Collection included, or one saved or opened earlier | The file itself, read when the search runs, with the metadata it stores and the `<meta>` data of local pages beside it. Page metadata is kept per page file with its size and date, so a search rereads only pages that changed, within the folder-scan bounds and with cancellation. A remembered collection that is not in My Library can be removed from the targets. |
  | A collection whose own URL is on OSP's host, `opensourcephysics.github.io` | OSP's prebuilt search document, requested once per day at most and only after the collection's full URL has qualified; the cached collection when there is none. |
  | The built-in ComPADRE tree | OSP's prebuilt search document for that query, as Tracker requests it, so ComPADRE can be searched by author and keyword without opening its subjects; the cached responses of opened subjects as well. The query is a built-in address, so the request discloses nothing about the user's library. |
  | A web collection on any other server, also one that an OSP library lists | The cached collection as MoTrack last fetched it: names, types, the metadata the file stores and the metadata of pages the user has viewed. Nothing derived from it is sent to OSP's host, and no OSP document is attached to it ([#422](https://github.com/mgradwohl/MoTrack/issues/422)). |

- **Live collections.** A folder opens as Tracker builds it: `_`-prefixed names skipped, `<name>_info.html` as the
  page of a file or folder with its `<title>` as the name, archives typed as Tracker experiments when they hold a
  `.trk`, empty sub-folders left out, remaining HTML files listed first. Save As… turns it into an XML collection.
- **Reference defects.** #213, #265, #266 and #300 keep their corrected behavior with L1's independent expected
  values; #301's rules are deliberate safety differences. §12 lists further observations made while reading for
  this design.
- **Not shared with Tracker:** the cache (§5) and the recent lists. Tracker Online, the Data Tool Online and
  SwingJS behavior are outside the desktop baseline.

## 8. Interface

**Window.** The browser is a non-modal top-level window with its own menu bar (File, Collections, Manage, Help),
as in Tracker, so the command map is nearly one to one and integration needs one action in the workspace (open
question 9). A toolbar holds the URL field with Open and Save a copy…, the search field with its targets button,
the Edit toggle and Refresh. Collections are tabs: a tree on the leading side, the description with a details
strip on the trailing side, a splitter between them. With no tab open the window shows a short introduction. The
status bar shows the current transfer with a progress bar and Cancel, the offline banner, and notes such as the
ComPADRE corrections.

**Tree model.** `CollectionTreeModel` is a `QAbstractItemModel` over the tab's tree. A ComPADRE subject node shows
a "Loading…" child until its records arrive and an error row with Retry when they do not. Changes are emitted as
insertions, removals, moves and `dataChanged`, never a reset, so the view keeps its place and assistive technology
does not reread the tree. Roles give the name, a type icon, an accessible text with the type ("Tracker experiment:
Ball toss"), the tool tip with the metadata, and the node key.

**Describing a node.** A node shows its own page when the collection names one outside an archive, a thumbnail the
collection or ComPADRE names, and otherwise the generated description. For a local or downloaded archive the page
and thumbnail come from inside it; for a local or downloaded movie or image a thumbnail is decoded from the file
(the movie's first frame, through the existing `motrack_media` reader). A remote archive or movie that has not
been downloaded offers "Download to see the page and preview", which downloads it as Open would without opening it.

**Editor.** The Edit toggle is enabled for a writable local XML collection, and not for Recent, search results,
live or remote collections. Edits go through a `QUndoStack` per tab; each command is one model operation of
`motrack_library` (add, remove, move, paste, set a field, set the type, set metadata). Fields commit on Enter or
focus-out, show an inherited base path as placeholder text marked "inherited", and reject values the model refuses
with a message under the field. Choosing a target, page or base folder with a file dialog offers the relative form
when the file is under the base path.

**Library Manager.** A dialog with four pages and a Close button: My Library (entries with name and URL; add,
remove, reorder), Search targets (check boxes, Select all, Select none, Remove for a remembered local collection),
Storage (the browse cache by host with sizes, Clear per host and Clear all, the budget, the cache and downloads
folders with Open folder and Change location…, Delete unmodified downloads) and Imported libraries. Sizes are
measured off the GUI thread and filled in as they arrive.

**Localization.** Every visible string goes through `tr`. `tools/translations.py` already reads OSP's `tools`
bundle, which holds the browser's strings, so entries whose English text matches are seeded from Tracker's
translations; the rest are machine-translated and left `unfinished`, as the 2026-11-21 and 2026-11-22 decisions
require. Each slice with strings updates the catalogs. L1's `ComPadreLabels` are filled from `tr` at the interface
boundary. Sizes and dates use `dataDisplayLocale()`; URLs, paths and file names are shown as written, hosts in
prompts also in ASCII.

**Right to left.** Layouts mirror with the application direction: the tree moves to the right and the toolbar
reverses. URL and path fields stay left-to-right. The description's base direction follows the locale, and `dir`
attributes in a page are honoured. I6.14 adds an Arabic or Hebrew offscreen check to its tests.

**Keyboard and accessibility.** Every command has a menu item; the tree, the description, the fields and the
status bar's Cancel are in the tab order. Ctrl+N, Ctrl+O and Ctrl+S are Tracker's; Enter opens the selected node,
F5 refreshes, Escape cancels the current transfer, Ctrl+L and Ctrl+F focus the URL and search fields, Ctrl+W
closes a tab, the context-menu key opens a node's menu, and Ctrl+Tab moves between collection tabs. Links in the
description are reachable with Tab; Tracker's pane is not focusable. Every field has a label with a mnemonic and
an accessible name; errors and offline state are text in the status bar, which is exposed to assistive
technology; nothing depends on colour alone.

## 9. Testing

No automated test uses the Internet.

| Part | How it is tested |
| --- | --- |
| Policy, limits, sanitizer, sniffing, names, search, editing operations, live-collection builder (`motrack_library`) | Qt-free unit tests in `motrack_tests`, table-driven. Every cell of §4's table is a test row, the redirect column included, with L1's `collection-paths.xml` for #301, the canonical-form fixtures and every literal private-host form. The sanitizer and the search parser also get fuzz seeds and a bounded random test. Search cases include the tip's examples from U20 and mixed-operator queries where 6.3.5 and the tip differ. |
| Loaders, cache, archive reader, download manager, library store (`motrack_library_service`) | A scripted `FakeTransport` supplies responses from committed fixtures (synthetic collections, the L1 ComPADRE samples, redirects to every refused kind, wrong lengths, stalls, errors, oversized and over-compressed bodies, hostile names and `Content-Disposition`). Tests wait on the service's signals. They cover cancellation at each stage, stale results after a tab closes or reloads, offline, refetching, the budget, a corrupt index, two stores sharing one cache folder, part files after every failure, self- and mutually-referencing libraries (#300), the `cache` property being ignored (#301), and Tracker's library found in each folder of §7. The archive reader is compared with `TrackerArchive` on one archive per rule (§3). |
| The Qt Network adapter | A `QTcpServer` on the loopback interface in the test process records each request and serves scripted HTTP. Tests assert the exact header set, that no cookie comes back, that NTLM and Negotiate challenges get no credentials, that a `Location` with `file:`, a UNC form, `data:`, `qrc:` or a private host is not followed, and that a `file:`, `qrc:` or `data:` URL is refused before a request exists. Certificate refusal is tested against a loopback TLS server with a committed throwaway certificate from a test CA (dated before July 2019, so macOS's 825-day rule for server certificates does not apply). |
| Browser, editor and Manager (`motrack_library_ui`) | Offscreen tests in a new executable, `motrack_library_ui_tests`, with its own CTest entry and 60-second limit, on the fake transport and temporary folders for cache, downloads and settings. They wait with `QTest::qWaitFor` for observable state (a row, the status text, a signal), never for a time. `QAbstractItemModelTester` watches the tree model. Cases: open, navigate, lazy ComPADRE nodes, search and Show Original, each consent, confirm and refuse path of the policy, the desktop hand-off through an injected opener, links, images, offline and Retry, cancel during a download, closing the window during a download and with unsaved edits, restored tabs, editing with undo and redo, copy and paste, save, Save As, the changed-on-disk question, every Manager action, keyboard-only operation and a right-to-left run. Responsiveness is tested with a fake transport that never answers: the window must keep processing a posted event, and the service's entry points assert the GUI thread while its workers assert they are not on it. |
| Integration (I6.18) | Workspace tests: an `openRequested` file opens as a tab through the ordered queue; a collection file routes to the browser; an opened local archive appears in Recent; quitting with an unsaved collection asks first. |
| Compatibility with Tracker | L1's `library-oracle` already compares loading and writing with the pinned OSP classes. The reference-lane slice I6.21 adds headless Java cases that need no network: the live-collection builder against `createCollectionFromDirectory` on a fixture folder, collections saved by MoTrack's editor (each editing operation) and nodes copied by MoTrack loaded by OSP and compared with the model, and the search matcher on fixture collections. The pinned 6.3.5 JAR checks the queries that 6.3.5 and the tip read alike; the tip's grammar needs the source-built post-6.3.5 reference, which is a candidate and not pinned, so until it is pinned those cases are expected values derived from the tip's source and marked as such. Until I6.21 lands, the MoTrack slices carry fixtures with independently derived expected values. |

**Manual checks**, recorded in the PR that closes I6 (I6.19) with the tested revision and platform: browsing the two
OSP libraries and ComPADRE on a real connection on Windows, macOS and Linux; opening an experiment, a video and an
archive with documents from each; disconnecting the network during a download; an authenticating proxy if one is
available; one comparison of OSP's real prebuilt search documents and library files with MoTrack's reading of
them, through `--library-extra` as L1 did; a collection made in MoTrack opened in Tracker 6.3.5, and one made in
Tracker opened and edited in MoTrack, including copy and paste between them.

**Evidence of parity**: the oracle cases above; the command map of §2 checked item by item against a running
Tracker; and the library corpus manifest, which pins every downloadable ComPADRE and OSP library experiment with
its record: for each, MoTrack's browser model must reach the manifest's file (including the ten that Tracker
cannot reach, #213) without the network, from saved responses supplied with `--library-extra` (they are not
committed). That shows the browser reaches every published experiment; it does not by itself establish full
Tracker parity.

## 10. Implementation slices

One behavior per PR. Each PR depends on merged PRs only, updates the R24 row and this status line, and adds its
strings to the catalogs. "Edits" lists the existing files a slice changes; everything else it adds is new.
`CMakeLists.txt` source lists, CI steps and `translations/*.ts` are shared registration lines, rebased as PRs
merge.

**Lanes.** I6.1 to I6.17b edit no file of the model and persistence lane: nothing under `src/model/`, and none of
`src/tracker_archive.*`, `src/legacy_project.*`, `src/main_window.*`, `src/workspace_window.*`,
`src/document_session.*`, `tests/corpus_probe.cpp`, `tools/corpus.py` or `tools/reference/*`. They do not depend on
B2.4a and can start now. Three slices are different and are marked: I6.18 edits `src/workspace_window.*`; its
precondition, B2.4a, has merged (PR #409), and it has to be claimed and ordered against B3.2 and B3.3, which
change the window code. I6.20 edits `src/tracker_archive.*` and came before I6.7. I6.21 edits `tools/corpus.py`,
`tools/reference/*` and `tests/corpus_probe.cpp` and needs the Linux-only Java harness, so it belongs to the
reference lane.

Pure rules, in `motrack_library` (Qt-free; tests in `motrack_tests`):

| Slice | Content | Edits | After | Exit |
| --- | --- | --- | --- | --- |
| **I6.1** Access policy. Implemented: [PR #432](https://github.com/mgradwohl/MoTrack/pull/432), [guide](library-collections.md#access-policy) | Origins with their kind, host and fetch-time address class, `decideAccess` with its reason codes, `CheckedTarget`, the private-host forms, the limits (`src/library/access_policy.*`, `limits.hpp`) | `docs/library-collections.md` | — | Every cell of §4's table, the redirect column included, every canonical-form fixture and literal host form, and every fixture of #301 has a test. |
| **I6.2** HTML sanitizer. Implemented: [PR #511](https://github.com/mgradwohl/MoTrack/pull/511), [guide](library-collections.md#description-html) | `sanitizeHtml` with its bounds; the title, meta and redirect readers (`src/library/html.*`) | — | — | Allowlist and bounds tested; fuzz seeds; no input makes it exceed its bounds. |
| **I6.3** Search grammar. Implemented ([PR #430](https://github.com/mgradwohl/MoTrack/pull/430)) | The tip's grammar and its evaluation over a text predicate; each matching record listed and counted once ([#418](https://github.com/mgradwohl/MoTrack/issues/418)) (`src/library/search.*`) | — | — | Tests for the tip's grammar, syntax errors with positions, the 6.3.5 differences and #418's case. |
| **I6.4** Content kinds and names. Implemented: [PR #515](https://github.com/mgradwohl/MoTrack/pull/515), [guide](library-collections.md#downloads) | Content sniffing, the structural file-name rule and extension list, ComPADRE parameter encoding applied when a request's query is composed (`src/library/content_kind.*`, `file_names.*`) | `src/library/compadre.*` | — | Every supported kind and each hostile name class tested; valid ComPADRE queries unchanged byte for byte; the targets `loadComPadreTree` stores are unchanged, so the library oracle and its known differences in `tools/corpus.py` are untouched. |
| **I6.17a** Editing operations | Add, remove, move, paste, set a field, the type or metadata on a collection tree; the clipboard text format with Tracker's `base_path` rule (`src/library/edit_operations.*`, `clipboard_text.*`) | — | — | Each operation reloads equal through L1; committed Tracker-written clipboard text parses. |

Services, in the new `motrack_library_service` (Qt Core and Qt Network; tests on the fake transport):

| Slice | Content | Edits | After | Exit |
| --- | --- | --- | --- | --- |
| **I6.5a** Transport. Implemented: [PR #519](https://github.com/mgradwohl/MoTrack/pull/519), [measurements](#access-policy) | Qt Network in the build and the prerequisite probe with a TLS backend per platform; `Transport`, the Qt adapter with its scheme refusal, headers, redirects, TLS, proxy and credential rules; error values; Work offline; all requests off the GUI thread with a transfer timeout ([#420](https://github.com/mgradwohl/MoTrack/issues/420)) (`src/library_service/transport.*`, `qt_transport.*`, `library_error.*`, `tests/fake_transport.hpp`) | `tools/prereqs/*`, `.github/workflows/ci.yml` (staging), `CONTRIBUTING.md` | I6.1 | Adapter tests of §9 pass on Windows, macOS and Linux; the staged builds load a TLS backend; §12's points on TLS backends and credentials are answered in this document. |
| **I6.5b** Address pinning. Implemented: [PR #519](https://github.com/mgradwohl/MoTrack/pull/519), [measurements](#access-policy) | Name resolution by the transport, the private-address rule on resolved addresses, connecting to the checked address (`resolver.*`) | `src/library_service/qt_transport.*` | I6.5a | Either pinned connections are shown to work on all three platforms, with HTTP/2 and proxy behavior recorded, or the limit is recorded in §4 and §12 and the rule stays with literal forms. A negative result does not hold any other slice. |
| **I6.6** Cache store. Implemented: [PR #524](https://github.com/mgradwohl/MoTrack/pull/524) | The content-addressed store keyed by the full normalized URL ([#419](https://github.com/mgradwohl/MoTrack/issues/419)), index, freshness, budget, two-process safety (`cache_store.*`) | — | I6.5a | Corrupt index, hash mismatch, budget and shared-folder tests pass; two URLs that differ only in the query never share an entry. |
| **I6.7** Archive reader. Implemented: [PR #530](https://github.com/mgradwohl/MoTrack/pull/530) | `LibraryArchiveReader`: list, bounded read, verify (`archive_reader.*`) and its comparison test with `TrackerArchive` | — | I6.1, I6.20 | Same verdict as `TrackerArchive` on one archive per rule taken from its source; the by-name read of an unsafe-named info page works and nothing else reads an unsafe member; nothing is written to disk; cancellable. |
| **I6.8** Downloads | The download manager: part files, verification by content, naming, the network mark, the downloads folder and its record, kept by full URL (#419) (`download_manager.*`) | — | I6.4, I6.6, I6.7 | A cancelled or failed download leaves no destination file; every kind and every refusal is tested. |
| **I6.9** Loaders | Loading a URL or file into a model tree; libraries with sub-libraries and imports under a visited set (#300); the `<url>/<name>.xml` rule; XML with a document type declaration stays refused ([#421](https://github.com/mgradwohl/MoTrack/issues/421)) (`collection_loader.*`, `library_service.*`) | — | I6.2, I6.6 | Every L1 fixture loads off the GUI thread; cycles are reported; stale and cancelled results are dropped. |
| **I6.10** ComPADRE client | The tree, lazy record loading, the subject toggle (#213, #266, encoded parameters) (`compadre_client.*`) | — | I6.9 | The L1 samples load through the service; a failed subject leaves the tree usable. |
| **I6.11** Live collections | The folder scan and the Qt-free builder (`directory_scan.*`, `src/library/directory_collection.*`) | — | I6.2, I6.7, I6.9 | A fixture folder gives the tree §7 describes; bounds and cancellation tested. |
| **I6.12** Library store | My Library, recent collections, Recent resources, open tabs, search exclusions, each entry's origin; finding and importing Tracker's library (`library_store.*`) | — | I6.9 | Tracker's file is found in each folder of §7; `cache` is ignored; an entry without an origin record gets the strictest origin; the saved document reloads equal. |
| **I6.13** Search service | Targets and their data per §7, the prebuilt documents for OSP-hosted collections and the ComPADRE tree, cancellable search (`search_service.*`) | — | I6.3, I6.10, I6.12 | Each row of §7's search table has a test, the ComPADRE tree's document included; #422's regression test: with a collection on another server named `tracker_library.xml` among the targets, no request for it goes to OSP's host and no OSP document is attached to it, while the built-in targets still get theirs; the format of OSP's real prebuilt documents is compared once locally (`--library-extra`) before the slice merges. |

Interface, in the new `motrack_library_ui` (tests in `motrack_library_ui_tests`):

| Slice | Content | Edits | After | Exit |
| --- | --- | --- | --- | --- |
| **I6.14** Read-only browser | The window, tabs, `CollectionTreeModel`, the description view with images, the URL field, Refresh, Collections and Open recent, the status bar with Cancel, offline behavior, restored tabs; a test-only `motrack_library_preview` executable, not staged or installed (`src/library_ui/library_browser_window.*`, `collection_tree_model.*`, `description_view.*`) | — | I6.2, I6.10, I6.12 | Offscreen tests on all three platforms, keyboard-only and right-to-left; the responsiveness tests of §9 (#420); the layout bounds measured and fixed. |
| **I6.15** Opening resources | Policy prompts, downloads with progress, node descriptions from local archives and media, Save a copy…, the desktop hand-off, ending at a verified local file and `openRequested` (`library_prompts.*`, `open_controller.*`) | `src/library_ui/library_browser_window.*` | I6.8, I6.11, I6.14 | Every consent, confirm and refuse path is reachable and tested; nothing reaches the desktop except by the rule of §4. |
| **I6.16a** Search interface | The search field, the targets button, the results tab, Show Original, the "Not found" and syntax-error feedback (`search_panel.*`) | `src/library_ui/library_browser_window.*` | I6.13, I6.14 | Search, cancellation, results and both kinds of feedback tested with the keyboard alone. |
| **I6.16b** My Library and the Manager | Add this to My Library, Recent with Remove, `LibraryManagerDialog` with its four pages, storage accounting, clearing and relocation, the import offer (`library_manager_dialog.*`, `storage_page.*`) | `src/library_ui/library_browser_window.*` | I6.15 | Every Manager action has a test; clearing storage never deletes a modified download or changes a file's origin. |
| **I6.17b** Authoring | The editor with undo on I6.17a's operations, the type menu and choosers, clipboard copy and paste, New, Save, Save As…, the changed-on-disk check, the save prompt on close, live collections saved as XML, Export My Library… (`src/library_ui/collection_editor.*`) | `src/library_ui/library_browser_window.*` | I6.16b, I6.17a | Unedited saves are byte-identical; every editor command undoes and redoes; the close prompt keeps the window open on Cancel. |

Marked slices:

| Slice | Content | Edits | After | Exit |
| --- | --- | --- | --- | --- |
| **I6.18** Workspace integration | File ▸ Library Browser…; `openRequested` connected to `WorkspaceWindow::openFiles`; collection and library files routed from the open queue to the browser; opened local archives added to Recent; Quit asking about unsaved collections first, as Tracker does ([`Tracker.java`][TRK950]); the service owned by the application; the user guide's text for the browser: the command map, the differences list, and making and sharing a collection | `src/workspace_window.*` (the action is inserted there, where the window already adds its own actions to each experiment's File menu; `src/main_window.*` is not edited), `src/desktop_launch.*`, `src/main.cpp`, `README.md`, `docs/workspace-sessions.md`, `docs/tracker-commands.md` if B3.3 has created it, workspace tests | B2.4a (merged) and I6.15; a claim ordered with B3.2 and B3.3 | A library resource opens as a tab from the menu in an offscreen test; the application starts and quits without any request when the browser was never opened (#86's library part). |
| **I6.19** Acceptance | The manual checks and parity evidence of §9, the R24 row, and the closing evidence for #92, #213 (browser part), #300, #301 and #418 to #422 | `docs/migration-plan.md` | I6.17b, I6.18 | The former phase-11 gate holds with recorded evidence on Windows, macOS and Linux; open differences from Tracker are listed, not hidden. |
| **I6.20** One archive rule. Implemented: [PR #528](https://github.com/mgradwohl/MoTrack/pull/528) | The member-name rules, the ZIP reader's settings and the bounds moved to `motrack_archive_members`, for `TrackerArchive` and `LibraryArchiveReader` | `src/tracker_archive.*` | Agreed with the model lane | One definition; no change in behavior: the archive tests pass unchanged. |
| **I6.21** Reference cases | The Java oracle cases of §9 and MoTrack's side of each comparison | `tools/corpus.py`, `tools/reference/*`, `tests/corpus_probe.cpp` | I6.11, I6.17a; done in the reference lane, on Linux | The cases run on Linux CI; MoTrack's fixtures are replaced by, or checked against, the oracle's values. |

## 11. Open questions

**Decided (maintainer, 2026-11-28): all fifteen as recommended.** The recommendations below are requirements, and
the design above already follows them. The questions keep their numbers and their alternatives, because other
sections refer to them and to record why each choice was made. A decision can be revisited with the maintainer
before its slice is built.

1. **Share Tracker's cache or keep a separate one?** Recommendation: separate (§5). Sharing saves repeated
   downloads for people who use both applications, at the cost of trusting an unverified, collision-prone layout
   that another program rewrites.
2. **Whose My Library file?** Recommendation: MoTrack's own `Library` document with an import of Tracker's on first
   use (found by Tracker's own folder rule, §7) and an explicit export. Using Tracker's `my_library.xml` directly
   would keep one list for both applications, but Tracker rewrites that file whole when its browser closes and
   stores its own cache path and open tabs in it, so each application would overwrite the other's changes, and
   the file's folder differs from machine to machine.
3. **Where does an opened resource live?** Recommendation: a visible downloads folder (`MoTrack/Library` in
   Documents), a new file per download, opened like any local file. The alternative, opening from the cache as
   Tracker does, puts the user's edits where cache management deletes them.
4. **Images in description pages.** Recommendation: load same-origin images automatically and others on request.
   Loading none would lose most thumbnails and figures; loading all, as Tracker does, lets any page make the
   application contact any host.
5. **Plain `http:`.** Recommendation: try `https:` first and use `http:` only after consent for that host. Older
   collections name `http:` servers; refusing them outright would break those, and using them silently exposes
   what the user opens.
6. **First network use.** Recommendation: opening the Library Browser is the consent; it fetches the two OSP
   library lists then, at most once a day, and nothing happens before that. The alternative is a one-time
   question when the browser first opens.
7. **Imported libraries and Export My Library.** Tracker's code and strings have them but 6.3.5's interface cannot
   reach them. Recommendation: provide them, since an imported library in an existing file is shown in the menu
   and could otherwise never be removed.
8. **Prebuilt search documents: for which collections, and how is ComPADRE searched?** Recommendation, the rule
   of [#422](https://github.com/mgradwohl/MoTrack/issues/422): only for a collection whose own URL is on OSP's host and for the built-in ComPADRE
   tree, each chosen by its full URL, so ComPADRE stays searchable by author and keyword without opening its
   subjects, as in Tracker, and nothing derived from another server's collection reaches OSP's host. Tracker asks
   for every web collection by the last segment of its URL, which tells the OSP host the names of collections on
   other servers and can attach OSP's document to a foreign collection of the same name. Two alternatives: also
   ask for collections on other hosts that OSP's own library lists name, whose addresses OSP already publishes;
   or ask for none, which leaves OSP's collections and ComPADRE searchable only through what the user has opened.
9. **A separate window or a dock in the workspace?** Recommendation: a separate window with its own menus, as in
   Tracker. It keeps the command map close, works beside any experiment, and keeps I6 out of the workspace files
   until I6.18.
10. **Download bounds.** Recommendation: the values of §4 (544 MiB for archives, 2 GiB for other media with a
    question above 256 MiB, 1 GiB of browse cache), adjustable in Preferences (I8).
11. **What a remote archive or video shows before it is downloaded.** Recommendation: the generated description,
    any page and thumbnail the collection itself names, and "Download to see the page and preview". Tracker reads
    the whole remote file when the node is shown, which costs the download without the user asking. A middle way,
    range requests for the archive's directory and two members, depends on each server and can come later.
12. **Restoring tabs.** Recommendation: restore them, loading each when it is first shown, so opening the browser
    costs at most one collection request. Tracker loads every restored tab at once; restoring none would drop a
    Tracker behavior.
13. **Certificate errors and proxies.** Recommendation: no way past a certificate error and no proxy password
    prompt in I6. A school whose proxy inspects TLS has its certificate in the system store, which MoTrack uses;
    one that has not installed it gets no library access until it does. The alternative is a per-host exception
    the user confirms, which is the habit attackers rely on.
14. **Asking before the desktop opens a web address.** Recommendation: ask once per host per browser session,
    showing the full address. Never asking is Tracker's behavior; always asking makes a collection of links
    tedious.
15. **Handing a local PDF or HTML file to the desktop.** Tracker never asks. Recommendation: no question for a
    file the user named or one inside a folder the user opened as a live collection; one question for a file
    named by a local collection document, which may have come from someone else; and for a local path named by a
    remote document, a PDF only after the confirmation of §4 and no hand-off of HTML at all. The alternatives are
    to ask every time, or to confirm HTML from a remote document like any other local target.

## 12. Not verified

- Nothing in §1 was observed in a running Tracker. In particular the 800 ms question, the requests made on
  selection, the event-thread calls and whether saving an experiment opened from the library writes into the OSP
  cache are readings of the source.
- No server was contacted: the current ComPADRE responses, whether the prebuilt search documents exist under the
  names the code derives and what they contain, redirect behavior and `Content-Disposition` headers are unknown. L1
  recorded the response schema on 2026-11-22. I6.19 compares real documents once.
- The published help says search matches whole terms and needs opened, cached collections; the 6.3.5 source
  matches substrings and has the background loading that would fill that cache switched off. Which the application
  does was not run.
- Whether Windows' `My Documents` link in a profile leads to a redirected Documents folder was not checked; §7's
  import looks in both places for that reason.
- Qt: read from the 6.8.3 source were the headers Qt adds, the local-file, `qrc:` and `data:` handling, HTTP/2
  being allowed by default, the default redirect policy and the decompression threshold. Checked only in the
  Windows SDK of this checkout: the module and the Schannel plugin. Established in I6.5a ([PR #519](https://github.com/mgradwohl/MoTrack/pull/519),
  §4 "As implemented and measured in I6.5a and I6.5b"): Qt offers the signed-in user's NTLM or Negotiate credentials unless
  the request sets `AuthenticationReuseAttribute` to `Manual`, which MoTrack does; the exact HTTP/1.1 header set;
  that Qt removes dot segments on the wire. The TLS backends: Schannel on Windows; on Linux, Qt's OpenSSL backend,
  which loads the system's OpenSSL 3 (`libssl3`, a deployment dependency that setup installs and `check-prereqs.sh`
  checks); on macOS, the backend Qt's package provides. Each staged build carries Qt Network and its TLS plugins,
  and its smoke test loads a backend and prints its name. Established in I6.5b (same PR): a connection pinned to a
  checked address keeps the name for `Host` and certificate verification, measured with Schannel. Not established,
  so not used: pinning under HTTP/2 (pinned requests use HTTP/1.1) and behind a proxy (the proxy resolves the name);
  the exact headers under HTTP/2; server name indication on macOS and Linux, which CI's pinning test covers only
  through the certificate check.
- The existing `motrack_media` reader's interface was not read for the movie thumbnail of §8; I6.15 confirms it or
  drops movie thumbnails to a recorded difference.

**Reference observations** made while reading the source. None was reproduced in a running Tracker. Each now has
a MoTrack issue with its evidence and, where filed, an upstream report; the triage rows are added in a separate
change. The slice named with each implements MoTrack's rule. The permalinks below pin the revisions this design
read; the OSP `swingJS` branch has since moved to `9457a54`, where the same code is a few lines further down.

- [#418](https://github.com/mgradwohl/MoTrack/issues/418) ([osp#65](https://github.com/OpenSourcePhysics/osp/issues/65)). At the OSP tip, `addWithAllChildren` has
  `if (resource.getResourceCount() == 0);` with a stray semicolon ([tip source][TLB3951-3956]). The matching
  collection is added by `searchAddResource` in any case; the stray semicolon also adds every collection nested
  in it, so the result's count includes collections and nested records are listed more than once. MoTrack's rule
  is in §7. I6.3.
- 6.3.5's cache path for a ComPADRE download is `osp-www_compadre_org/osp/document/<download_filename>`, without the
  query that identifies the document, and an existing file is returned without a request, so two records whose
  files share a name would open the same file ([`getCacheFile`][RL904], [`download`][RL1621]). The 73 ComPADRE
  documents of the library corpus have distinct names today. [#419](https://github.com/mgradwohl/MoTrack/issues/419) ([osp#66](https://github.com/OpenSourcePhysics/osp/issues/66)); MoTrack
  keys the cache and downloads by the full URL (§5). I6.6 and I6.8.
- Network requests run on the event thread when a node is selected and on Refresh, with a connect timeout only
  ([`setCommandField`][LTP420], [`isURLAvailable`][RL1896]). [#420](https://github.com/mgradwohl/MoTrack/issues/420) ([osp#67](https://github.com/OpenSourcePhysics/osp/issues/67)); MoTrack's
  rule is §6. I6.5a and I6.14.
- ComPADRE responses are parsed with the XML parser's default settings ([`load`][CP68-72]); L1's parser already
  refuses document type declarations, and the loaders keep that.
  [#421](https://github.com/mgradwohl/MoTrack/issues/421), not filed upstream. I6.9.
- Search documents are requested from the OSP host for every HTTP path in the user's libraries, named by the last
  segment of its URL, any query string included ([`loadSearchResourceMap`][LB2636]). That discloses the names of
  collections on other servers and can attach OSP's document to a foreign collection of the same name.
  [#422](https://github.com/mgradwohl/MoTrack/issues/422)
  ([osp#68](https://github.com/OpenSourcePhysics/osp/issues/68)); MoTrack's rule is in §7. I6.13.

<!-- Reference permalinks, generated from the labels used above. -->

[LB110-130]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L110-L130
[LB230-326]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L230-L326
[LB420]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L420
[LB575]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L575
[LB770]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L770
[LB827]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L827
[LB903]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L903
[LB947]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L947
[LB1016]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L1016
[LB1332]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L1332
[LB1432]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L1432
[LB1822]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L1822
[LB1842-1851]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L1842-L1851
[LB2074]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2074
[LB2113]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2113
[LB2317]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2317
[LB2366]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2366
[LB2441]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2441
[LB2472]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2472
[LB2544]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2544
[LB2601]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2601
[LB2636]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2636
[LB2724]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2724
[LB2814]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2814
[LB2892]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L2892
[LB3079]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3079
[LB3222]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3222
[LB3309]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3309
[LB3410]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3410
[LB3670]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3670
[LB3691]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3691
[LB3728]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3728
[LB3752]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3752
[LB3874]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryBrowser.java#L3874
[LTP127]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L127
[LTP420]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L420
[LTP607]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L607
[LTP635]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L635
[LTP739]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L739
[LTP785]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L785
[LTP896]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L896
[LTP962]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L962
[LTP1274]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L1274
[LTP1486]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L1486
[LTP1629]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L1629
[LTP1652]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L1652
[LTP2176]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L2176
[LTP2230]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L2230
[LTP2464]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L2464
[LTN266]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreeNode.java#L266
[LTN784]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreeNode.java#L784
[LM537-541]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryManager.java#L537-L541
[LM539]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryManager.java#L539
[LM691]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryManager.java#L691
[LM733]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryManager.java#L733
[LM878]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryManager.java#L878
[LIB115-130]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/Library.java#L115-L130
[LIB258-275]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/Library.java#L258-L275
[LIB320]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/Library.java#L320
[LIB437-439]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/Library.java#L437-L439
[LIB510-512]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/Library.java#L510-L512
[RL101-105]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L101-L105
[RL174]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L174
[RL696]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L696
[RL758]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L758
[RL884]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L884
[RL904]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L904
[RL1093]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L1093
[RL1240]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L1240
[RL1471]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L1471
[RL1621]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L1621
[RL1896]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L1896
[RL1934]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/ResourceLoader.java#L1934
[CP68-72]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryComPADRE.java#L68-L72
[CP149]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryComPADRE.java#L149
[RT591]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/display/OSPRuntime.java#L591
[RT663]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/display/OSPRuntime.java#L663
[RT1717-1757]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/display/OSPRuntime.java#L1717-L1757
[TLB3557]: https://github.com/OpenSourcePhysics/osp/blob/d49c6ecf41f48dc53fa85af1806241b46f7a90b4/src/org/opensourcephysics/tools/LibraryBrowser.java#L3557
[TLB3629]: https://github.com/OpenSourcePhysics/osp/blob/d49c6ecf41f48dc53fa85af1806241b46f7a90b4/src/org/opensourcephysics/tools/LibraryBrowser.java#L3629
[TLB3951-3956]: https://github.com/OpenSourcePhysics/osp/blob/d49c6ecf41f48dc53fa85af1806241b46f7a90b4/src/org/opensourcephysics/tools/LibraryBrowser.java#L3951-L3956
[TLM395]: https://github.com/OpenSourcePhysics/osp/blob/d49c6ecf41f48dc53fa85af1806241b46f7a90b4/src/org/opensourcephysics/tools/LibraryManager.java#L395
[TF2154]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TFrame.java#L2154
[TF2894]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TFrame.java#L2894
[TF3026]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TFrame.java#L3026
[TIO954]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TrackerIO.java#L954
[TIO2179]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TrackerIO.java#L2179
[TIO2302]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TrackerIO.java#L2302
[TIO2449]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TrackerIO.java#L2449
[TMB556]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TMenuBar.java#L556
[TTB844]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TToolBar.java#L844
[TRK950]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/Tracker.java#L950
[PD1237-1359]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/PrefsDialog.java#L1237-L1359
[QH227-308]: https://github.com/qt/qtbase/blob/c07c2d5a527a644d36e7853d55132ae38921682f/src/network/access/qhttpnetworkconnection.cpp#L227-L308
[QM1218-1231]: https://github.com/qt/qtbase/blob/c07c2d5a527a644d36e7853d55132ae38921682f/src/network/access/qnetworkaccessmanager.cpp#L1218-L1231
[QR1013-1028]: https://github.com/qt/qtbase/blob/c07c2d5a527a644d36e7853d55132ae38921682f/src/network/access/qnetworkrequest.cpp#L1013-L1028
