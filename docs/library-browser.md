# Library Browser (slice I6)

This is the design and implementation plan for slice I6 of wave 3 in the
[full-port plan](migration-plan.md#implementation-order-and-exit-gates): "Library Browser network, search and cache
(L1)", requirement R24. **Status:** design only ([PR #410](https://github.com/mgradwohl/MoTrack/pull/410)); nothing
here is implemented, and the open questions of §11 are not decided. MoTrack has the Qt-free collection
model of slice L1 ([library collections](library-collections.md), `src/library/`, merged) and no network code, no
cache, no search and no browser window. Sections 2 to 10 describe the intended design in the present tense; names
of new types, files and CMake targets are proposals. B2.4a is the next slice of the critical path and has not
merged; §10 says which I6 slices do not depend on it.

The reference is the source of Tracker 6.3.5: OSP
[`d56207b`](https://github.com/OpenSourcePhysics/osp/tree/d56207b0ae737458a31365d368f1c28e4bd3202a) and Tracker
[`dc064f9`](https://github.com/OpenSourcePhysics/tracker/tree/dc064f922fd924826fb42030b9cd5f5bbc720c9f), with the
OSP `swingJS` tip [`d49c6ec`](https://github.com/OpenSourcePhysics/osp/tree/d49c6ecf41f48dc53fa85af1806241b46f7a90b4)
for the changes of [upstream delta](upstream-delta.md) U20. **Everything §1 says about Tracker was read from that
source and the bundled help; nothing was run, and no library content was downloaded.** §12 lists what could not be
verified that way. The [published help page](https://opensourcephysics.github.io/tracker-website/help/library_browser.html)
was read as a secondary source; where it and the 6.3.5 source disagree, §1 says so.

## Requirements

| Requirement or issue | What I6 delivers |
| --- | --- |
| R24 | Local and remote collections, the tree with its metadata and description page, ComPADRE browsing, search, My Library and imported libraries, recent resources, cache management, downloads, opening a resource in a tab, authoring and sharing collection files, the Library Manager; defined offline, cancel and error behavior. |
| R25 | Translated strings with catalogs updated, keyboard access to every command, right-to-left layout, labelled controls. |
| R26 | No network, parsing, caching, hashing or directory scanning on the GUI thread; cancellation; interrupted transfers leave existing files intact; clean shutdown with transfers in flight. |
| [#92](https://github.com/mgradwohl/MoTrack/issues/92) | Downloads are recognized by their content, not by a URL suffix or `Content-Type` alone; bounded, cancellable transfers. |
| [#301](https://github.com/mgradwohl/MoTrack/issues/301), [#300](https://github.com/mgradwohl/MoTrack/issues/300) | Remote collections cannot make MoTrack open local, UNC, `file:` or `jar:` targets silently; description HTML is rendered without scripts; ComPADRE parameters are encoded; sub-library cycles are reported; a library's `cache` value is ignored. |
| [#213](https://github.com/mgradwohl/MoTrack/issues/213), [#266](https://github.com/mgradwohl/MoTrack/issues/266), [#265](https://github.com/mgradwohl/MoTrack/issues/265) | The browser uses L1's corrected ComPADRE attachment choice, record handling and relative paths, and shows the difference. |
| [#86](https://github.com/mgradwohl/MoTrack/issues/86) | The library part of the network inventory: no request before the user opens the browser, a Work offline switch, and a documented list of destinations. |

The wave-3 exit gate for this slice (former phase 11) is: reference collections and portable experiments open with
relative paths and documents intact; offline and interrupted transfers preserve existing local work.

## Starting point

- `motrack_library` (no Qt, no file or network access) loads, edits and saves `LibraryResource`, `LibraryCollection`
  and `Library` documents byte-compatibly with OSP, maps ComPADRE REST responses to collections, resolves paths as
  OSP does and classifies them (`resolvePathChecked`, `PathKind`). Its Java oracle runs on Linux CI.
- The build finds Qt `Widgets`, `LinguistTools`, `Concurrent` and `Multimedia`. Qt Network is part of the pinned Qt
  6.8.3 SDK but no target links it.
- The workspace opens local files through `WorkspaceWindow::openFiles`, one ordered queue with file-identity checks
  ([opening from the desktop](workspace-sessions.md#opening-from-the-desktop)); archives open under the member-name,
  4096-member and 512 MiB rules of the [format guide](native-format.md#unsafe-and-non-project-archive-members),
  and a `.zip` experiment never saves into the `.zip`. `src/main_window.*` and `src/workspace_window.*` are being
  rewritten by B2.4a.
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
- The user's files live in `<home>/Documents/OSP/` (`My Documents` on Windows): `my_library.xml` (a `Library`),
  `my_collection.xml` (an empty "My Collection", created with the library) and `recent_collection.xml`
  ([`getBrowser`][LB230-326], [`getOSPPath`][LB3728], [`getRecentCollection`][LB827]).
- Closing the browser asks to save edited collections, records the open tabs and rewrites `my_library.xml` whole,
  including the cache directory in use ([`exit`][LB575], [saver][LIB437-439]). Loading a library sets the
  process cache directory from its `cache` property when none is set yet ([loader][LIB510-512]).

### Opening collections and resources

- A path opens from the Collections menu, File ▸ Open Recent (six entries), File ▸ Open… (files and folders), the
  toolbar URL field, or an `.xml` file dropped on the window ([`loadTab`][LB770], [`refreshRecentMenu`][LB2317],
  [`open`][LB2366], [`doCommand`][LB2113], [drop handler][LB3874]). A URL without an extension is tried as
  `<url>/<name>.xml` first.
- [`loadResource`][LB903] decides what a path is: a ComPADRE query, a folder (a "live" collection built from its
  files, with `<name>_info.html` pages and `_`-prefixed names skipped, [`createCollectionFromDirectory`][LB1016]), an
  XMLControl document of a library class, or a single file wrapped in a resource ([`createResource`][LB947]). The
  Tracker file filter accepts `.trk`, `.trz`, `.pdf`, `.htm(l)`, video extensions, any web `.zip`, and a local
  `.zip` that holds a `.trk` ([`TrackerDLFilter`][LB3752]).
- Each collection is a tab with a tree and an HTML pane. Selecting a node shows its page and puts its absolute
  target in the URL field; the status line shows its metadata. Selecting a ComPADRE subject node loads its records
  ([selection listener][LTP739], [`loadResources`][CP149]). Double-clicking a node, or pressing Open, opens it; a
  single click on the already selected node asks "Do you want to open …?" after 800 ms ([`checkLoadEvent`][LTP785]).
- The description is the node's HTML page when it has one, otherwise generated text with the name, type, a
  thumbnail and lists of child resources ([`getHTMLString`][LTN266]). Pages inside an archive are copied to the
  cache with their images ([`copyHTMLToOSPCache`][RL1093]). The pane is a Swing `JEditorPane` given the page URL, so
  it loads the page's remote images itself ([`HTMLDisplayer`][LTP2464]); activated links go to the desktop browser
  ([hyperlink listener][LTP127]). Author, contact and keywords come from the page's `<meta>` tags
  ([`getMetadataFromHTML`][LB3691]); a `<!--redirect:…-->` comment replaces the page path
  ([`getRedirectFromHTMLCode`][LB3670]).
- Opening a resource ([`processTargetSelection`][LB1822], [`openLibraryResource`][TF2894]): PDF, HTML and URL
  resources go to the desktop browser; an `.xml` collection opens as a tab; `.trk`, `.trz` and `.zip` open as
  Tracker tabs through `TrackerIO.openFromLibrary`, a web archive being downloaded into the cache first
  ([`loadTRZ`][TIO2179]); videos open as a new tab; Data resources open in the Data Tool. ComPADRE's
  `ServeFile.cfm` downloads are named by the record's `download_filename`. While a resource loads, the status line
  turns yellow and names it; Escape or a click on the line cancels.
- The Download button saves the target to a chosen file ([`doDownload`][LB2074]).
- Tracker opens a `LibraryCollection` file given to its own File ▸ Open in the browser ([`loadCollection`][TIO2449]),
  and silently adds every local `.trz` or `.zip` experiment it opens to the Recent collection, at most 18
  ([`addToLibrary`][TIO954], [`TabLoader`][LB3410]).

### Search

- The search field takes terms joined by ` AND ` and ` OR ` with parentheses; 6.3.5 applies mixed operators left to
  right ([`searchCollectionFor`][LB2814]). A term matches a resource whose name, type name or any metadata value
  contains it, ignoring case ([`searchResourceFor`][LB2892]). Results open in a "Search Results" tab with one node
  per query and ComPADRE hits first ([`searchFor`][LB2724]); a result's menu has Show Original
  ([`getPopup`][LTP1486]).
- Search targets are the web collections of the libraries plus the documents in the cache's `Search` folder; each
  can be switched off (`no_search_paths`) ([`loadSearchPathMap`][LB2544], [`chooseSearchTargets`][LB2601]). A target
  without a cached search document is fetched from `https://opensourcephysics.github.io/resources/Search/<file>`,
  a prebuilt copy of the collection with its metadata ([`loadSearchResourceMap`][LB2636]). The code that would
  build those documents locally by loading every node in the background is switched off in 6.3.5 and at the tip
  ([`allowBackgroundNodeLoading`][RT591], [its use][LTP2176]), although the published help still says that
  collections must be opened and cached before they can be searched.
- The tip replaces the grammar with a reverse-Polish evaluator: `AND`, `OR`, `NOT`, `&`, `|`, `!`, parentheses and
  quoted phrases, `NOT` binding tighter than `AND`, and `AND` tighter than `OR`; a syntax error ends the search; the
  result node is named `'phrase' (N)` in lower case ([`RPN`][TLB3629], [`searchAddResource`][TLB3557]).

### Cache

- The OSP cache is `<home>/AppData/Local/OSP/Cache` on Windows, `~/Library/Caches/OSP` on macOS and
  `~/.config/OSP/Cache` on Linux ([constants][RL101-105], [`getDefaultOSPCache`][RL758]). A URL maps to
  `osp-<host with dots as underscores>/<path>/<file name>`, without the query ([`getCacheFile`][RL904]); search
  documents go to `Search/` ([`getSearchCacheFile`][RL884]).
- A cached file is used whenever it exists; nothing is revalidated ([`download`][RL1621]). Refresh on a root node
  deletes the collection's search document and reloads; on another node it deletes the cached page and thumbnail
  ([refresh button][LB1332]).
- The Library Manager's Cache tab lists the host folders with their sizes, clears one host or all, and moves the
  cache to another folder ([`refreshCacheTab`][LM733], [`clearOSPCache`][RL1240], [`setOSPCache`][RL696]). Tracker's
  Preferences dialog has the same controls ([cache panel][PD1237-1359]).

### Authoring and the Library Manager

- A local `.xml` collection that is writable can be edited (Open Editor): Add Resource, Add Collection, Copy, Cut,
  Paste, Move Up, Move Down and Show Metadata; fields for Name, Type, HTML File, Base URL, Resource, Author, Contact,
  Keywords and further name/value metadata; a field's menu converts a path between relative and absolute
  ([`getPopup`][LTP1486], [`doMouseClick`][LTP1274]). Copy puts the node's XMLControl text on the system clipboard
  and Paste accepts clipboard text that parses as a library resource ([copy][LTP607], [paste][LTP635]). Cut is the
  only way to delete. Copy Node also works in read-only collections.
- File ▸ New Collection writes `temp_<n>.xml` in the OSP folder and asks for a name on the first save; Save, Save
  As… and the Save Edits/Discard Edits menu of the editor button; closing a changed tab asks Save/Don't save/Cancel
  ([`createNewCollection`][LB3079], [`save`][LB2441], [`saveAs`][LB2472], [`saveChanges`][LTP1652]).
- The Library Manager has three tabs: Collections (My Library's entries: Add, Remove, Move Up, Move Down, a name
  and a URL), Cache, and Search Targets (a check box per target, Select All, Select None, and Delete for local
  search documents) ([tabs][LM537-541], [`refreshSearchTab`][LM691]). An Imported Libraries tab exists in the code
  but is commented out in 6.3.5 and at the tip ([6.3.5][LM539], [tip][TLM395]); `Library.importLibrary` is reachable
  only from code, and `getCloneForExport` has no caller in the browser ([`getCloneForExport`][LIB320]). The
  resource strings for "Import Library" and "Export My Library…" remain. A tab's menu has Add this to My Library
  ([tab menu][LB1432]).
- Sharing, per the help: upload the resources, set the collection's base URL to the server folder, and give others
  the collection file or its URL.

### Network behavior

- `ResourceLoader` tests the connection when the class loads, by requesting a style sheet from
  `opensourcephysics.github.io` ([static block][RL174], [`WEB_CONNECTED_TEST_URL`][RT663]); a background
  request of the kind [#86](https://github.com/mgradwohl/MoTrack/issues/86) records. A failed test leads to an
  OK/Retry/"Don't show this again" dialog ([`showWebConnectionDialog`][RL1934]).
- Selecting a node requests its target to decide whether to show the URL in red
  ([`setCommandField`][LTP420], [`isURLAvailable`][RL1896]), and that request, Refresh on a root node, Add this to
  My Library and the manager's Add run on the event thread. Selecting an archive or video node without a cached
  thumbnail reads the remote file to make one ([`ThumbnailLoader`][LTN784]); listing a remote archive's members
  streams the whole archive ([`readZipContents`][RL1471]).
- Requests use Java's `URL` and `HttpURLConnection` defaults: no custom headers, redirects and certificates as the
  JVM decides. `ResourceLoader`'s download applies no size limit and no check of the content
  ([`download`][RL1621]); ComPADRE XML is parsed with a default `DocumentBuilderFactory` ([`load`][CP68-72]).
- A library that lists itself as a sub-library overflows the stack
  ([#300](https://github.com/mgradwohl/MoTrack/issues/300), [`addSubLibrary`][LIB115-130]).

## 2. Capabilities and where they live

Every row is a capability of Tracker 6.3.5 or of the upstream tip. "Browser" is MoTrack's Library Browser window,
"Manager" its Library Manager dialog.

| Tracker command and location | MoTrack |
| --- | --- |
| Tracker: File ▸ Open ▸ Library Browser…, and the Open button's menu ([menu][TMB556], [toolbar][TTB844]) | File ▸ Library Browser… in the workspace window (I6.7) |
| Browser: Collections ▸ My Library, ComPADRE Library, Tracker Home Library, Shared Library, imported libraries | Browser: Collections menu, same groups and order |
| File ▸ Open… (file or folder); drop an `.xml` | File ▸ Open collection… and File ▸ Open folder as collection… (native dialogs choose files or folders, not both); drop a collection file or a folder |
| File ▸ Open Recent | File ▸ Open recent |
| Toolbar URL field and Open button | The same; Ctrl+L focuses the field |
| Tabs; File ▸ Close Tab, Close All Tabs; a tab's Close | The same, with close buttons on tabs and Ctrl+W |
| Tab menu ▸ Add this to My Library | The same, and Collections ▸ Add this collection to My Library |
| ComPADRE tab icon that expands or contracts the subject list | A "Main subjects only" toggle on the ComPADRE tab |
| Tree, description pane, metadata in the status line and tool tips | Tree and description pane; metadata in a details strip under the description and in tool tips |
| Double-click, or Open, opens the resource in Tracker | Double-click, Enter or Open: download, verify, then open in a workspace tab (I6.5, I6.7) |
| Download button | Save a copy… |
| Search field; Search targets button | The same; Ctrl+F focuses the field |
| Search result ▸ Show Original | The same |
| Refresh button | Refresh (F5) |
| Status line that cancels on click or Escape | Status bar with progress and a Cancel button; Escape |
| Recent collection; its Remove | Collections ▸ My Library ▸ Recent; Remove |
| Tracker adds opened local archives to Recent | The same (I6.7) |
| Tracker opens a collection file in the browser | The same (I6.7) |
| File ▸ New Collection, Save, Save As… | The same |
| Open Editor / Close Editor with Save Edits and Discard Edits | Edit collection toggle; leaving with changes asks Save, Discard or Cancel |
| Editor buttons and fields; Set relative / Set to absolute | The same, plus Delete, Undo and Redo |
| Tree node ▸ Copy Node in any collection | The same |
| Manage ▸ collections, cache and search targets (Library Manager tabs) | Manager pages My Library, Storage and Search targets |
| Cache: per-host Clear, Clear Cache, Set Cache Directory; the same in Tracker's Preferences | Manager ▸ Storage; Preferences links there (I8) |
| Imported libraries (shown in the menu; adding and exporting not reachable in the interface) | Shown in the menu; Manager ▸ Imported libraries adds and removes them; File ▸ Export My Library… (open question 7) |
| Help ▸ Library Browser Help…, Message Log, About | Help ▸ Library Browser help; the log and About are the application's (I8) |
| Data resources open in the Data Tool | Disabled with a reason until I4 provides the Data Tool |
| EJS resources open WebEJS in the desktop browser | An explicit "Open in WebEJS" link that shows its destination; MoTrack does not open EJS models |

**Deliberate differences**, for the user guide, each with its reason:

1. **Nothing remote is opened or fetched without a rule** (§4). Tracker follows every target and loads every image.
   Local, UNC, `file:` and `jar:` targets named by a document from the web need confirmation; a target that climbed
   out of its server (`../` past the host) is refused (#301).
2. **Descriptions are sanitized and cannot run or load arbitrary content** (§4). Links open in the desktop browser
   only for `http:` and `https:`.
3. **Opening a resource never edits a cache file.** Tracker opens downloads from its cache, where Clear Cache
   deletes them. MoTrack saves the download as a visible file first (§5).
4. **A separate cache** with verified, content-addressed files, validators and a size budget; Tracker's cache is
   not read or written (§5, open question 1).
5. **No connection test, no request on selection, no background requests.** Availability is learned from the
   request the user asked for. A Work offline switch stops all requests (#86).
6. **Certificate errors and insecure downgrades are refused**; plain `http:` needs consent per host (§4).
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

## 3. Architecture

| Layer | CMake target | Depends on | Contents |
| --- | --- | --- | --- |
| Model and pure rules | `motrack_library` (exists) | `motrack_osp`, the C++ standard library | L1, plus: the access policy (§4), limits, the HTML sanitizer and the `<title>`, `<meta>` and redirect readers, the search grammar and matcher, content sniffing, safe file names, the live-collection builder over a directory listing supplied by the caller, node editing operations, and the clipboard text format. No Qt, no I/O. |
| Services | `motrack_library_service` (new) | `motrack_library`, `motrack_archive`, Qt Core, Qt Network | The `Transport` interface and its Qt Network implementation; the cache store; the download manager; loaders that turn a URL or path into a model tree (collections, libraries with their sub-libraries, ComPADRE trees and records, folders); the search runner; the store for My Library, recent lists and settings. No Qt Gui or Widgets. |
| Interface | `motrack_library_ui` (new) | `motrack_library_service`, Qt Widgets | `LibraryBrowserWindow`, the tree model, the description view, the editor panel, `LibraryManagerDialog`. It does not link `motrack_workspace`: opening a resource emits `openRequested(LibraryOpenRequest)` with a verified local path. |
| Integration | `motrack_workspace` (exists) | `motrack_library_ui` | A menu action, the connection from `openRequested` to `WorkspaceWindow::openFiles`, routing of collection files, feeding opened archives to Recent, and the close handshake (I6.7). |

The scientific model and the project data model do not change and gain no dependency. `motrack_library` stays free
of Qt so its rules run in the corpus probe and under fuzzing. Decoding thumbnails needs Qt Gui and therefore
happens in `motrack_library_ui`, off the GUI thread; the service hands over size-checked bytes.

**Networking through Qt Network.** `QNetworkAccessManager` sits behind a small `Transport` interface (start a
request with a policy-checked URL, receive headers, body chunks, the redirect chain and a result; abort). Reasons:

- It is already in the pinned Qt SDK, so there is no new dependency to pin, build with vcpkg, license or update. The
  Windows SDK in use has `Qt6Network` and the Schannel TLS plugin; I6.2 extends the prerequisite probe to prove the
  module and a TLS backend on all three platforms (§12).
- It uses each platform's TLS stack, certificate store and proxy settings, which schools commonly configure.
- Redirects can be handled one hop at a time (`ManualRedirectPolicy`), cookies and credentials can be refused, and
  a reply can be aborted, which the policy in §4 needs.
- libcurl would add a dependency and a certificate bundle to maintain; FFmpeg's protocol layer is not built for
  document downloads; three native HTTP APIs would be three implementations to test.

The interface keeps Qt Network out of every test except the adapter's own, and lets a later change of transport
touch one file.

## 4. Security and privacy

A collection, a library file, a ComPADRE response, an HTML page and every downloaded file are untrusted input,
whether they came from the web, from a local file somebody e-mailed, or from the clipboard.

### Access policy

`library::decideAccess(origin, target, purpose)` is a pure function returning allow, confirm (with a reason code)
or refuse (with a reason code). The origin is where the naming document came from: typed or chosen by the user,
a built-in default, a local document, or a remote document with its URL. The purpose is *browse* (automatic:
collection documents, pages, images, thumbnails) or *open* (the user asked for this target). The target is first
resolved and classified by L1's `resolvePathChecked`; **classification happens before any file-system call**,
because merely testing whether `\\server\share\x` exists starts an SMB session.

| Target, as classified | Named by the user | From a local document | From a remote document |
| --- | --- | --- | --- |
| `https:` | browse, open | browse, open | browse, open |
| `http:` | upgrade to `https:`; plain `http:` after consent for that host | the same | the same; never as a downgrade from an `https:` document |
| Local relative or absolute path | browse, open | browse, open | browse: never; open: confirm, showing the resolved path |
| UNC share, `file://host/…` | browse, open (the user chose it) | browse: never; open: confirm | browse: never; open: confirm, default Cancel |
| `file:` (local) and `jar:` | as the path they name | as the path they name | browse: never; open: confirm |
| A result that left its origin without a new one (`../` past the host) | not applicable | refuse | refuse |
| Windows device paths (`\\.\`, `\\?\`), reserved device names | refuse | refuse | refuse |
| Any other scheme (`ftp:`, `smb:`, `mailto:`, `javascript:`, `data:` …) | refuse | refuse | refuse |
| Loopback, link-local and private-range hosts, `localhost` | allow | allow | refuse when the document's own host is public |

Further rules:

- **Redirects** are followed by MoTrack, not by the transport: at most five, each hop checked by the same policy
  with the original document as origin, never from `https:` to `http:`. The final URL is recorded and shown for a
  download.
- **TLS**: TLS 1.2 or later, the platform's certificate store, and no way to continue past a certificate error. The
  message names the host and the error.
- **Credentials**: no cookies are stored or sent, no `Referer`, and an authentication challenge from a server fails
  the request without a prompt. The system proxy is used; I6.2 must show with a test server that no credentials are
  offered to an origin server that asks for NTLM or Negotiate (§12).
- **What is sent**: the request line, `Host`, `User-Agent: MoTrack/<version>`, `Accept-Encoding` and the cache
  validators `If-None-Match`/`If-Modified-Since`. No operating system, locale, user name, machine name or
  identifier. ComPADRE parameter values are percent-encoded before they join the query.
- **Destinations** when the user opens the browser with the defaults: `opensourcephysics.github.io` (library lists,
  the OSP collections, prebuilt search documents) and `www.compadre.org` (tree, records, thumbnails, downloads),
  then whatever hosts the opened collections name. The user guide lists them. MoTrack makes no request at startup,
  no connectivity probe and no request for a node that is merely selected, except its description page and
  thumbnail under the rules below.
- **Work offline** (a checkable item in the browser, remembered): no request leaves the process; everything cached
  or downloaded still works.

### Description HTML

The description view is a `QTextBrowser`, which renders a subset of HTML 4 and CSS and has no script engine, plug-in
loader or form submission. On top of that:

- `library::sanitizeHtml` (Qt-free) parses the page with a tolerant tokenizer under a size and nesting bound and
  emits only an allowlist: headings, paragraphs, line breaks, lists, emphasis, block quotes, preformatted text,
  tables, horizontal rules, `a[href]`, `img[src, alt, width, height]`, `dir` and `lang`. Scripts, styles, frames,
  objects, forms, `base`, `link`, `meta` refresh, event attributes and every URL that is not `http:` or `https:` are
  dropped. L1 already escapes the ComPADRE fields it inserts; the record's own description goes through the
  sanitizer.
- The view's `loadResource` returns only images the service already fetched under the policy; nothing loads
  implicitly. Images are fetched when the page came over `http(s)` and the image has the same scheme, host and
  port as the page or the collection, within the image limits. Other images show a placeholder with a "Load images
  from *host*" action (open question 4). A page read from a local file loads local images beside it and no remote
  ones.
- Links never navigate the view. An `http(s)` link shows its full URL in the status bar on focus or hover and opens
  in the desktop browser on activation; any other link is inert and says why.
- A page's `<meta>` metadata and `<title>` are read as text. A `<!--redirect:…-->` path is an ordinary target under
  the access policy.

### Limits

Initial values; each implementing slice fixes them with tests at the boundary.

| Input | Bound |
| --- | --- |
| Collection, library or ComPADRE document | 16 MiB, inside `osp::ParseLimits`; 50,000 resources |
| HTML page | 1 MiB; 64 levels of nesting |
| Image or thumbnail | 4 MiB; 4096 × 4096 pixels decoded; 32 images and 16 MiB per page |
| Archive download (`.trz`, `.zip`) | `MAX_TRACKER_ARCHIVE_BYTES` (544 MiB), then the existing archive rules |
| Other media download | 2 GiB; confirmation above 256 MiB or when the size is unknown |
| Redirects | 5 |
| Sub-libraries and imports | Depth 8 and 256 documents, as tabsets; each document once (#300) |
| Connections | 4, at most 2 per host |
| Time | 15 s to connect; 30 s without a byte |
| Folder scan for a live collection | Depth 16; 20,000 entries; links out of the folder are not followed |
| Search | 5,000 results shown; the rest counted |

A download is also refused when the destination volume lacks the declared size plus a margin.

### Downloads and archives

- The body streams to `<destination>.part` while a SHA-256 is computed; the destination appears only by renaming
  the verified file, and an existing file is never replaced. Cancel, an error, a size mismatch against
  `Content-Length` or a bound deletes the part file.
- The content decides what the file is (#92): a ZIP signature is opened with `TrackerArchive` under the existing
  member-name, member-count and expanded-size rules and must list a `.trk` to be an experiment; XMLControl text is
  classified by its root class (experiment, tabset, collection, library); movies, images, PDF and HTML are
  recognized by signature. The declared type, `download_filename`, `Content-Disposition`, the URL suffix and
  ComPADRE's `TrackerSet` hint choose the icon before the download and the file name after it, never the handling.
  Content that matches no supported kind is not opened; the user may still save a copy.
- File names are made by MoTrack: the base name only, NFC, without control characters, path separators, trailing
  dots or spaces or reserved device names, at most 150 characters, with the extension of the sniffed kind. Nothing
  from the network chooses a directory.
- MoTrack does not unpack archives into the cache. A page or thumbnail inside an archive is read from the verified
  file through `TrackerArchive` into memory. Tracker's opening of an archive's supplemental HTML and PDF files in
  desktop applications is not part of I6.
- There is no publisher checksum or signature to verify against; integrity is TLS, the declared length and the
  structural checks above. The recorded SHA-256 detects later changes to the local file.

### What is written, and where

| Data | Location | Removed by |
| --- | --- | --- |
| Browse cache: collection and library documents, ComPADRE responses, pages, images, thumbnails, prebuilt search documents | `QStandardPaths::CacheLocation` + `/library` | Manager ▸ Storage (per host or all); the size budget |
| Opened or saved resources | The downloads folder, by default `MoTrack/Library` in the user's Documents folder (open question 3), or the file the user chose | The user; Manager ▸ Storage ▸ Delete unmodified downloads |
| My Library, My Collection, Recent, search targets | `QStandardPaths::AppDataLocation` + `/library`, as OSP documents | The user, in the Manager |
| Window state, Work offline, per-host `http:` consent | The application's settings | Preferences (I8) |

Nothing is written into Tracker's `Documents/OSP` folder or its cache unless the user opens and saves a collection
file that lives there.

## 5. Cache and downloads

**A separate cache.** MoTrack does not read or write Tracker's OSP cache:

- Tracker's mapping from URL to file loses the query and turns dots into underscores, so different URLs can share
  a file, and it uses whatever file is at that path without any check. Reading it would import that trust; writing
  it would let MoTrack's files be picked up by Tracker under the same weak mapping.
- Tracker clears, moves and rewrites the cache without locking, and a `Library` file can point it elsewhere.
- MoTrack needs validators, hashes, sizes and access times per entry, which that layout cannot hold.

**Layout.** Bodies are stored once by content, `objects/<first two hex digits>/<SHA-256>`, written to a temporary
name and renamed. `index.json` maps each normalized URL to its final URL, validators, fetch time, length, SHA-256,
kind and last use; it is rewritten atomically (`QSaveFile`) under a `QLockFile`, so two MoTrack processes can share
the cache. No file name in the cache comes from the network. A missing or corrupt index empties the cache; a body
whose hash does not match is dropped.

**Freshness.** A cached document younger than a day is used without a request. An older one is revalidated with
its validators when online; if the request fails, the cached copy is shown with the date it was saved. Refresh
revalidates now. Offline, cached documents open and a banner says the browser is offline, with Retry; there is no
modal connection dialog.

**Budget.** The browse cache has a size budget (1 GiB by default) enforced by least-recent use after each write.

**Opening a resource** (open question 3): a local file opens where it is. A remote resource is downloaded into the
downloads folder under a collision-free name, verified, recorded in the index with its hash, and only then handed
to the workspace, as camera capture does with a recording. Opening the same resource again reuses the file while
its hash is unchanged, so it also opens offline; if the user has since saved changes into it, MoTrack leaves that
file alone and downloads a fresh copy beside it. Edits therefore never live in a place that cache management
deletes, and the workspace needs no notion of a remote source.

**Save a copy…** downloads to a file the user chooses, with the same checks, and opens nothing.

## 6. Threading and lifetime

`LibraryService` is a `QObject` on the GUI thread with an asynchronous interface: each call returns a `RequestId`
and the result arrives by a queued signal carrying it. It owns one I/O thread (the `Transport`, the cache index and
transfer state live there) and one two-thread pool for CPU and file work. It does not use the workspace's pools,
so library work cannot delay decoding, tracking or saving, and I6 needs no change to `WorkspaceServices`.

| Work | Thread | Cancellation and stale results |
| --- | --- | --- |
| Requests, redirects, streaming to a part file, hashing | Library I/O thread | Aborting the reply; the part file is deleted. The result carries the `RequestId`. |
| Parsing collections, libraries and ComPADRE responses; loading sub-libraries; sanitizing HTML; sniffing and validating downloads; scanning a folder; building search targets and searching | Library pool | A shared cancel flag, checked between documents, between nodes and at least every 64 KiB of input. |
| Decoding thumbnails | Library pool, in `motrack_library_ui` | The same flag; a result for a node that no longer shows is dropped. |
| Saving a collection or the library | Library pool, from an immutable snapshot | Not cancelled once started; the save is short and atomic. |
| The tree model, the description view, editing, the Manager, prompts | GUI | Synchronous. |

- **Identity.** A tab has a `TabId` and a load generation; a node has a key assigned by the tree model, never a
  row number or pointer. Every request records the tab, generation and node it is for. A result is applied only
  when all three still match: closing a tab, reloading it, removing the node or starting another navigation makes
  the earlier result stale, and it is dropped without touching the model. A newer request for the same tab and
  purpose cancels the older one; finishing an old request cannot cancel its successor.
- **Values across threads** are immutable: byte arrays, plain structs and `shared_ptr<const Resource>` trees. The
  editable tree of a tab lives on the GUI thread; a save takes a copy.
- **Ownership.** The application owns the service through a `shared_ptr`; the browser window holds it too, and
  the Manager is a child of the browser window. Workers hold no pointer to a widget, model or window.
- **Closing the browser window** hides it, cancels browse requests and keeps a download that is opening a resource;
  the status of that transfer returns when the window is shown again. A finished download opens in the workspace
  only if its request was not cancelled.
- **Shutdown.** The service's destructor sets the cancel flag, aborts every reply on the I/O thread, deletes part
  files, stops the thread and waits for the pool. A file-system call blocked by an unresponsive share cannot be
  interrupted, as the workspace guide already notes for file checks; the policy keeps such paths to explicit,
  confirmed opens.
- **Errors** are values with a code and its parameters, translated in the interface: offline, refused by policy
  (with the rule), DNS, connection, TLS, HTTP status, timeout, too large, not enough space, not the expected
  content, malformed document (with L1's property path), cancelled. They appear in the status bar and in the description pane of the affected
  node, with Retry where retrying can help. A failed refresh never replaces a loaded collection; a failed download
  never leaves a destination file.

## 7. Compatibility

- **Collection and resource files.** MoTrack reads and writes `LibraryCollection` and `LibraryResource` documents
  through L1: an unedited document is saved byte for byte, an edited one keeps every property MoTrack does not
  model, and a new one equals what OSP's `XMLControlElement` writes. `resources` is written as an array, which
  Tracker 6.3.5 and the tip both read; an ArrayList is read as on the tip. New files use the encoding and line
  endings of the [text policy](../CONTRIBUTING.md#tracker-compatibility-exceptions). Before replacing a file,
  MoTrack checks that it is still the file it loaded (identity and hash) and asks before overwriting a changed one.
- **Library files.** MoTrack keeps its own `Library` document in OSP's format (open question 2). On first use it
  offers to import Tracker's `Documents/OSP/my_library.xml`: the collection entries and names, the imported and
  sub-library paths, the search exclusions; never `cache`, and remote `open_tabs` are listed under Open recent
  instead of being fetched. Collection files are referenced where they are, so "My Collection" stays one file that
  both applications edit. Export My Library… writes a `Library` document as OSP's `getCloneForExport` builds it.
- **Clipboard.** Copy Node writes the node's XMLControl text as plain text, as Tracker does, so nodes can be copied
  between the two applications. Paste parses clipboard text with L1's loader under the limits.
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
- **Search.** The tip's grammar is the baseline (the plan tracks upstream; U20). 6.3.5's left-to-right reading of
  mixed `AND` and `OR` is not reproduced; the user guide gives the precedence. Matching is Tracker's: a
  case-insensitive substring of the name, the type name or a metadata value. The prebuilt search documents are
  fetched for selected web targets as Tracker does (open question 8), through the cache.
- **Live collections.** A folder opens as Tracker builds it: `_`-prefixed names skipped, `<name>_info.html` as the
  page of a file or folder with its `<title>` as the name, archives typed as Tracker experiments when they hold a
  `.trk`, remaining HTML files listed first. Save As… turns it into an XML collection.
- **Reference defects.** #213, #265, #266 and #300 keep their corrected behavior with L1's independent expected
  values; #301's rules are deliberate safety differences. §12 lists candidates noticed while reading for this
  design; they are not filed.
- **Not shared with Tracker:** the cache (§5) and the recent lists. Tracker Online, the Data Tool Online and
  SwingJS behavior are outside the desktop baseline.

## 8. Interface

**Window.** The browser is a non-modal top-level window with its own menu bar (File, Collections, Manage, Help),
as in Tracker, so the command map is nearly one to one and integration needs one action in the workspace (open
question 9). A toolbar holds the URL field with Open and Save a copy…, the search field with its targets button,
the Edit toggle and Refresh. Collections are tabs: a tree on the leading side, the description with a details
strip on the trailing side, a splitter between them. The status bar shows the current transfer with a progress
bar and Cancel, the offline banner, and notes such as the ComPADRE corrections.

**Tree model.** `CollectionTreeModel` is a `QAbstractItemModel` over the tab's tree. A ComPADRE subject node shows
a "Loading…" child until its records arrive and an error row with Retry when they do not. Changes are emitted as
insertions, removals, moves and `dataChanged`, never a reset, so the view keeps its place and assistive technology
does not reread the tree. Roles give the name, a type icon, an accessible text with the type ("Tracker experiment:
Ball toss"), the tool tip with the metadata, and the node key.

**Editor.** The Edit toggle is enabled for a writable local XML collection, and not for Recent, search results,
live or remote collections. Edits go through a `QUndoStack` per tab; each command is one model operation of
`motrack_library` (add, remove, move, paste, set a field, set metadata). Fields commit on Enter or focus-out, show
an inherited base path as placeholder text marked "inherited", and reject values the model refuses with a message
under the field. Choosing a target or page with a file dialog offers the relative form when the file is under the
base path.

**Library Manager.** A dialog with four pages: My Library (entries with name and URL; add, remove, reorder),
Search targets (check boxes, Select all, Select none), Storage (the browse cache by host with sizes, Clear per
host and Clear all, the budget, the cache and downloads folders with Open folder and Change location…, Delete
unmodified downloads) and Imported libraries. Sizes are measured off the GUI thread and filled in as they arrive.

**Localization.** Every visible string goes through `tr`. `tools/translations.py` already reads OSP's `tools`
bundle, which holds the browser's strings, so entries whose English text matches are seeded from Tracker's
translations; the rest are machine-translated and left `unfinished`, as the 2026-11-21 and 2026-11-22 decisions
require. Each slice with strings updates the catalogs. L1's `ComPadreLabels` are filled from `tr` at the interface
boundary. Sizes and dates use `dataDisplayLocale()`; URLs, paths and file names are shown as written.

**Right to left.** Layouts mirror with the application direction: the tree moves to the right and the toolbar
reverses. URL and path fields stay left-to-right. The description's base direction follows the locale, and `dir`
attributes in a page are honoured. I6.4 adds an Arabic or Hebrew offscreen check to its tests.

**Keyboard and accessibility.** Every command has a menu item; the tree, the description, the fields and the
status bar's Cancel are in the tab order. Enter opens the selected node, F5 refreshes, Escape cancels the current
transfer, Ctrl+L and Ctrl+F focus the URL and search fields, the context-menu key opens a node's menu, and
Ctrl+Tab moves between collection tabs. Links in the description are reachable with Tab; Tracker's pane is not
focusable. Every field has a label with a mnemonic and an accessible name; errors and offline state are text in
the status bar, which is exposed to assistive technology; nothing depends on colour alone.

## 9. Testing

No automated test uses the Internet.

| Part | How it is tested |
| --- | --- |
| Policy, limits, sanitizer, sniffing, names, search, editing operations, live-collection builder (`motrack_library`) | Qt-free unit tests in `motrack_tests`, table-driven. The policy table of §4 is one test row per cell, with L1's `collection-paths.xml` for #301. The sanitizer and the search parser also get fuzz seeds and a bounded random test. Search cases include the tip's examples from U20 and mixed-operator queries where 6.3.5 and the tip differ. |
| Loaders, cache, download manager, library store (`motrack_library_service`) | A scripted `FakeTransport` supplies responses from committed fixtures (synthetic collections, the L1 ComPADRE samples, redirects, wrong lengths, stalls, errors, oversized bodies, hostile names and `Content-Disposition`). Tests wait on the service's signals. They cover cancellation at each stage, stale results after a tab closes or reloads, offline, revalidation, the budget, a corrupt index, two stores sharing one cache folder, part files after every failure, self- and mutually-referencing libraries (#300) and the `cache` property being ignored (#301). |
| The Qt Network adapter | A `QTcpServer` on the loopback interface in the test process serves scripted HTTP: redirects, slow bodies, aborts, cookies that must not come back, and NTLM/Negotiate challenges that must get no credentials. Certificate refusal is tested against a loopback TLS server with a committed throwaway self-signed certificate where the platform backend can serve; otherwise it is a recorded manual check. |
| Browser, editor and Manager (`motrack_library_ui`) | Offscreen tests in a new executable, `motrack_library_ui_tests`, with its own CTest entry and 60-second limit, on the fake transport and temporary folders for cache, downloads and settings. They wait with `QTest::qWaitFor` for observable state (a row, the status text, a signal), never for a time. `QAbstractItemModelTester` watches the tree model. Cases: open, navigate, lazy ComPADRE nodes, search and Show Original, each confirm and refuse path of the policy, links, images, offline and Retry, cancel during a download, closing the window during a download, editing with undo and redo, copy and paste, save, Save As, the changed-on-disk question, every Manager action, keyboard-only operation and a right-to-left run. |
| Integration (I6.7) | Workspace tests: an `openRequested` file opens as a tab through the ordered queue; a collection file routes to the browser; an opened local archive appears in Recent; closing the application with an unsaved collection asks first. |
| Compatibility with Tracker | L1's `library-oracle` already compares loading and writing with the pinned OSP classes. I6 adds headless Java cases that need no network: the live-collection builder against `createCollectionFromDirectory` on a fixture folder, collections saved by MoTrack's editor (each editing operation) loaded by OSP and compared with the model, and the search matcher on fixture collections. The pinned 6.3.5 JAR checks the queries that 6.3.5 and the tip read alike; the tip's grammar needs the source-built post-6.3.5 reference, which is a candidate and not pinned, so until it is pinned those cases are expected values derived from the tip's source and marked as such. They run on Linux CI with the existing harness. |

**Manual checks**, recorded in the PR that closes I6 (I6.8) with the tested revision and platform: browsing the two
OSP libraries and ComPADRE on a real connection on Windows, macOS and Linux; opening an experiment, a video and an
archive with documents from each; disconnecting the network during a download; an authenticating proxy if one is
available; a collection made in MoTrack opened in Tracker 6.3.5, and one made in Tracker opened and edited in
MoTrack, including copy and paste between them.

**Evidence of parity**: the oracle cases above; the command map of §2 checked item by item against a running
Tracker; and the library corpus manifest, which pins every downloadable ComPADRE and OSP library experiment with
its record: for each, MoTrack's browser model must reach the manifest's file (including the ten that Tracker
cannot reach, #213) without the network, from saved responses supplied with `--library-extra` (they are not
committed). That shows the browser reaches every published experiment; it does not by itself establish full
Tracker parity.

## 10. Implementation slices

Each PR depends on merged PRs only, updates the R24 row and this status line, and adds its strings to the catalogs.
I6.1 to I6.6 touch neither `src/main_window.*` nor `src/workspace_window.*`, nor any file of the document model, so
they can start now. **I6.7 must wait until B2.4a has merged.** CMake source lists, CI steps and catalog files are
shared registration lines and are rebased as PRs merge.

**I6.1 — Policy and pure rules** (can start now)
- Content: `decideAccess` and its reason codes, the limits, `sanitizeHtml` with the title, meta and redirect
  readers, content sniffing, safe file names, ComPADRE parameter encoding, the search grammar and matcher. No
  application change.
- Files: new `src/library/access_policy.*`, `limits.hpp`, `html.*`, `content_kind.*`, `file_names.*`, `search.*`;
  `src/library/compadre.*` (encoding); tests `tests/library_policy_test.cpp`, `library_html_test.cpp`,
  `library_search_test.cpp`, `library_content_test.cpp`; `CMakeLists.txt`; `docs/library-collections.md`.
- Exit: every cell of the policy table, every limit and every fixture of #301 has a test; the search tests pass
  for the tip's grammar; coverage holds; the library stays free of Qt.

**I6.2 — Transport, cache and downloads** (after I6.1; can start now)
- Content: `motrack_library_service` with `Transport`, the Qt Network adapter, redirect and TLS handling, the cache
  store, the download manager with verification and the downloads folder, error values, Work offline. Qt Network
  joins `find_package`, the prerequisite probe (module and TLS backend on each platform) and the staged-build steps.
- Files: new `src/library_service/transport.*`, `qt_transport.*`, `cache_store.*`, `download_manager.*`,
  `library_error.*`; tests `tests/library_transport_test.cpp`, `library_cache_test.cpp`,
  `library_download_test.cpp`, `tests/fake_transport.hpp`; `CMakeLists.txt`, `tools/prereqs/*`,
  `.github/workflows/ci.yml` (staging), `CONTRIBUTING.md` (dependency list).
- Exit: the service tests pass on Windows, macOS and Linux; the adapter tests prove no cookies or credentials are
  sent and redirects obey the policy; a cancelled or failed download leaves no destination file; the staged builds
  load a TLS backend.

**I6.3 — Loaders, ComPADRE and search service** (after I6.2; can start now)
- Content: loading a URL, file or folder into a model tree; libraries with sub-libraries and imports under a
  visited set (#300); the ComPADRE tree and lazy record loading (#213, #266, encoded parameters); the prebuilt
  search documents; search across selected targets with cancellation; the library store (My Library, recent
  collections, Recent resources, search exclusions) and the import of Tracker's library.
- Files: new `src/library_service/collection_loader.*`, `compadre_client.*`, `directory_scan.*`,
  `search_service.*`, `library_store.*`, `library_service.*`; new `src/library/directory_collection.*`; tests
  `tests/library_loader_test.cpp`, `library_search_service_test.cpp`, `library_store_test.cpp`; the Java oracle
  cases for search and live collections (`tools/reference/`, `tools/corpus.py`).
- Exit: every L1 fixture and ComPADRE sample loads through the service off the GUI thread; cycles are reported;
  stale and cancelled results are dropped in tests; the oracle cases pass on Linux CI.

**I6.4 — Read-only browser** (after I6.3; can start now)
- Content: `motrack_library_ui` with `LibraryBrowserWindow`, tabs, `CollectionTreeModel`, the description view,
  the URL field, Refresh, search and results, the Collections and Open recent menus, the status bar with Cancel,
  offline behavior, policy prompts, and Open ending at a verified local file and the `openRequested` signal. A
  test-only executable `motrack_library_preview` shows the window against the real service for manual checks; it
  is not staged or installed.
- Files: new `src/library_ui/library_browser_window.*`, `collection_tree_model.*`, `description_view.*`,
  `library_prompts.*`; `tests/library_ui_test.cpp` (the new `motrack_library_ui_tests`),
  `tests/library_preview.cpp`; `CMakeLists.txt`, `translations/*.ts`.
- Exit: `motrack_library_ui_tests` passes offscreen on all three platforms, including keyboard-only and right-to-left
  runs; every policy prompt and refusal is reachable from the interface; nothing in the UI library blocks on I/O.

**I6.5 — My Library, Recent and the Library Manager** (after I6.4; can start now)
- Content: Add this to My Library, the Recent collection with Remove, Save a copy…, `LibraryManagerDialog` with its
  four pages, storage accounting, clearing and relocation, the first-use import offer.
- Files: new `src/library_ui/library_manager_dialog.*`, `storage_page.*`; `src/library_ui/library_browser_window.*`;
  tests; `translations/*.ts`.
- Exit: every Manager action has a test; clearing storage never deletes a modified download; the library document
  MoTrack writes loads in OSP's `Library.Loader` (oracle).

**I6.6 — Authoring** (after I6.5, which changes the same window files)
- Content: the editor with undo, clipboard copy and paste in Tracker's text format, New, Save, Save As…, the
  changed-on-disk check, live collections saved as XML, Export My Library…, and the user guide's section on
  making and sharing a collection.
- Files: new `src/library/edit_operations.*`, `clipboard_text.*`, `src/library_ui/collection_editor.*`;
  `src/library_ui/library_browser_window.*`; tests; the Java oracle case for edited collections; `README.md`;
  `translations/*.ts`.
- Exit: each editing operation round-trips through OSP's loader in the oracle; unedited saves are byte-identical;
  a node copied in MoTrack's format parses in OSP (oracle) and the reverse fixture pastes in MoTrack.

**I6.7 — Workspace integration** (after B2.4a has merged, and after I6.4; best after I6.6)
- Content: File ▸ Library Browser… and the toolbar entry; `openRequested` connected to `WorkspaceWindow::openFiles`;
  collection and library files routed from the open queue to the browser; opened local archives added to Recent;
  the application's close asking about unsaved collections first, as Tracker does ([`Tracker.java`][TRK950]); the
  service owned by the application; the command map in the user documentation.
- Files: `src/workspace_window.*`, `src/desktop_launch.*`, `src/main.cpp`, `CMakeLists.txt`, `README.md`,
  `docs/workspace-sessions.md`, `docs/tracker-commands.md` (if B3.3 has created it, otherwise the README),
  `translations/*.ts`, workspace tests.
- Exit: a library resource opens as a tab from the menu to the editor in an offscreen test; the application starts
  and quits without any request when the browser was never opened (#86's library part).

**I6.8 — Acceptance** (after I6.7)
- Content: the manual checks and parity evidence of §9, the user guide's differences list, the R24 row, and the
  closing evidence for #92, #213 (browser part), #300 and #301.
- Exit: the former phase-11 gate holds with recorded evidence on Windows, macOS and Linux; open differences from
  Tracker are listed, not hidden.

## 11. Open questions

Each needs the maintainer's decision; the design above assumes the recommendation.

1. **Share Tracker's cache or keep a separate one?** Recommendation: separate (§5). Sharing saves repeated
   downloads for people who use both applications, at the cost of trusting an unverified, collision-prone layout
   that another program rewrites.
2. **Whose My Library file?** Recommendation: MoTrack's own `Library` document with an import of Tracker's on first
   use and an explicit export. Using `Documents/OSP/my_library.xml` directly would keep one list for both
   applications, but Tracker rewrites that file whole when its browser closes and stores its own cache path and
   open tabs in it, so each application would overwrite the other's changes.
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
8. **Prebuilt search documents.** Recommendation: fetch them from `opensourcephysics.github.io/resources/Search/`
   for the selected web targets, as Tracker does, because they are how Tracker finds resources by author and
   keyword. Without them MoTrack would search names and types only until a collection's pages had been read.
9. **A separate window or a dock in the workspace?** Recommendation: a separate window with its own menus, as in
   Tracker. It keeps the command map close, works beside any experiment, and keeps I6 out of the workspace files
   until I6.7.
10. **Download bounds.** Recommendation: the values of §4 (544 MiB for archives, 2 GiB for other media with a
    question above 256 MiB, 1 GiB of browse cache), adjustable in Preferences (I8).

## 12. Not verified

- Nothing in §1 was observed in a running Tracker. In particular the 800 ms question, the requests made on
  selection, the event-thread calls and whether saving an experiment opened from the library writes into the OSP
  cache are readings of the source.
- No server was contacted: the current ComPADRE responses, whether the prebuilt search documents exist under the
  names the code derives, redirect behavior and `Content-Disposition` headers are unknown. L1 recorded the response
  schema on 2026-11-22.
- The published help says search matches whole terms and needs opened, cached collections; the 6.3.5 source
  matches substrings and has the background loading that would fill that cache switched off. Which the application
  does was not run.
- Qt Network was checked only in the Windows SDK of this checkout (the module and the Schannel plugin are present).
  The macOS and Linux backends, whether Qt offers the current user's credentials to a server that asks for NTLM or
  Negotiate, and whether a hostname that resolves to a private address can be detected before connecting are for
  I6.2 to establish; until then the private-address rule covers literal addresses and `localhost` only.
- The editor's type chooser and file choosers were read only as far as §1 states.

**Reference observations**, candidates from reading the source, not reproduced, not filed, and not in the
[triage](upstream-issues.md) on 2026-11-28:

- At the OSP tip, `addWithAllChildren` has `if (resource.getResourceCount() == 0);` with a stray semicolon, so a
  matching collection is always added to the search results with its children
  ([tip source][TLB3951-3956]).
- 6.3.5's cache path for a ComPADRE download is `osp-www_compadre_org/osp/document/<download_filename>`, without the
  query that identifies the document, and an existing file is returned without a request, so two records whose
  files share a name would open the same file ([`getCacheFile`][RL904], [`download`][RL1621]). The 73 ComPADRE
  documents of the library corpus have distinct names today.
- Network requests run on the event thread when a node is selected and on Refresh, with a connect timeout only
  ([`setCommandField`][LTP420], [`isURLAvailable`][RL1896]).
- ComPADRE responses are parsed with a default `DocumentBuilderFactory`, which does not disable document type
  declarations ([`load`][CP68-72]).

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
[LTP1274]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L1274
[LTP1486]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L1486
[LTP1652]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L1652
[LTP2176]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L2176
[LTP2464]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreePanel.java#L2464
[LTN266]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreeNode.java#L266
[LTN784]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryTreeNode.java#L784
[LM537-541]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryManager.java#L537-L541
[LM539]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryManager.java#L539
[LM691]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryManager.java#L691
[LM733]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/LibraryManager.java#L733
[LIB115-130]: https://github.com/OpenSourcePhysics/osp/blob/d56207b0ae737458a31365d368f1c28e4bd3202a/src/org/opensourcephysics/tools/Library.java#L115-L130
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
[TLB3557]: https://github.com/OpenSourcePhysics/osp/blob/d49c6ecf41f48dc53fa85af1806241b46f7a90b4/src/org/opensourcephysics/tools/LibraryBrowser.java#L3557
[TLB3629]: https://github.com/OpenSourcePhysics/osp/blob/d49c6ecf41f48dc53fa85af1806241b46f7a90b4/src/org/opensourcephysics/tools/LibraryBrowser.java#L3629
[TLB3951-3956]: https://github.com/OpenSourcePhysics/osp/blob/d49c6ecf41f48dc53fa85af1806241b46f7a90b4/src/org/opensourcephysics/tools/LibraryBrowser.java#L3951-L3956
[TLM395]: https://github.com/OpenSourcePhysics/osp/blob/d49c6ecf41f48dc53fa85af1806241b46f7a90b4/src/org/opensourcephysics/tools/LibraryManager.java#L395
[TF2154]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TFrame.java#L2154
[TF2894]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TFrame.java#L2894
[TIO954]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TrackerIO.java#L954
[TIO2179]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TrackerIO.java#L2179
[TIO2449]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TrackerIO.java#L2449
[TMB556]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TMenuBar.java#L556
[TTB844]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/TToolBar.java#L844
[TRK950]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/Tracker.java#L950
[PD1237-1359]: https://github.com/OpenSourcePhysics/tracker/blob/dc064f922fd924826fb42030b9cd5f5bbc720c9f/src/org/opensourcephysics/cabrillo/tracker/PrefsDialog.java#L1237-L1359
