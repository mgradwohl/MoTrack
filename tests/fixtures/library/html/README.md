# Description pages

Seed pages for the Library Browser's HTML sanitizer and page readers (slice I6.2,
[`src/library/html.hpp`](../../../../src/library/html.hpp)). `tests/library_html_test.cpp` sanitizes each of
them, checks every output with an independent validator, and uses them as the starting points of its random
mutations.

- `osp-generated.html` follows the layout of the pages that OSP writes (`LibraryResource.getHTMLCode` in Tracker
  6.3.5): a title, `<meta>` metadata, a style sheet and a body with a thumbnail.
- `hostile-vectors.html` holds scripts, event attributes, styles, frames, objects, forms and links or images with
  schemes other than `http:` and `https:`, also hidden with character references and spaces.
- `malformed.html` has unclosed and misnested elements, stray end tags, bad attribute values, bare `&` and `<`
  and an unclosed comment.
- `tables.html` has rows and cells that HTML closes or implies, spans beyond HTML's clamps and parts of tables
  outside a table.

The files are UTF-8. Invalid bytes and control characters are generated in the test rather than stored here.
