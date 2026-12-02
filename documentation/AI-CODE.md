# Documentation Instructions

These conventions keep the C++17 client user guide consistent with the sibling
Infinispan Hot Rod clients (Go, Java). They are adapted from the Go client's
`documentation/AI-CODE.md`.

## Content Organization

Documentation is written in AsciiDoc in the `documentation/` directory, as a
single book:

- **`index.adoc`** — the master/book file. Sets attributes (`:brandname:`, TOC,
  highlight.js, docinfo) and pulls in each chapter with `include::topics/*.adoc`.
  The include order *is* the book order.
- **`topics/*.adoc`** — one headless fragment per chapter (starts at `==`, no
  document title or attributes of its own; it renders only via `index.adoc`).
- **`docinfo/`, `css/`, `js/`** — the jsTree collapsible-TOC assets injected via
  `:docinfo: shared-head`.

Render locally with `scripts/build-docs.sh` (or `cmake --build <dir> --target
docs`); see the repository `README.md`.

## Scope: document shipped features only

`docs/STATUS.md` is the single source of truth for what has shipped. Do **not**
document a feature the client does not implement yet, and do not leave misleading
stubs. Add a chapter when its feature lands. Chapters that exist in the Go/Java
guides but not here yet (near caching, listeners, queries, transactions,
counters, multimap, typed caches/marshalling, bulk operations, cache
administration) are deferred, tracked in the STATUS.md backlog.

## Writing Style

### Voice and Tense
- **Active voice**, present tense, second person ("you").
- Never use first person ("we", "I").
- No contractions ("do not", not "don't").
- American English spelling.

### Formatting
- One sentence per line (hard wrap at sentence boundaries, not at column width).
- File paths, function names, type names, and class names: backticks (`` ` ``).
- Numbers below 10: spell out ("four"); 10 and above: numerals ("12").
- Avoid Latin abbreviations (use "for example" not "e.g.", "that is" not "i.e.").
- Use the `{brandname}` attribute in prose and headings instead of writing
  "Infinispan" literally.

### Code Blocks
Use `[source,cpp]` for C++ examples and `[source,shell]` for CLI commands:

```asciidoc
[source,cpp]
----
auto cache = RemoteCache::fromUri("hotrod://admin:password@localhost:11222");
cache.connect();
----
```

### Admonitions
```asciidoc
[NOTE]
====
Note content.
====
```
Use `NOTE`, `TIP`, `WARNING`, `IMPORTANT` as appropriate.

## Terminology

- **Cache** — the remote data structure; do not use "map" or "store" interchangeably.
- **Hot Rod** — two words, both capitalized; the binary protocol name.
- **SASL** — the authentication framework; mechanism names are uppercase
  (`SCRAM-SHA-256`, `PLAIN`, `EXTERNAL`, `OAUTHBEARER`).
- **TLS** / **mutual TLS** — not "SSL"; certificate material is PEM.
- **Put/Get/Remove** — use these verbs consistently for cache operations.

## When Creating New Documentation
1. Confirm the feature has shipped (`docs/STATUS.md`); if not, do not document it.
2. Add a chapter as a new `topics/<name>.adoc` fragment and wire it into
   `index.adoc` at the position matching the Go client's chapter order.
3. Include working C++ code examples drawn from `examples/` or the public API in
   `include/hotrod/`.
4. Mark any intentionally incomplete section with a `// TODO:` comment.
