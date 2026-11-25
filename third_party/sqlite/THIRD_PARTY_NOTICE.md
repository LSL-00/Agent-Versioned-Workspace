# Third-Party Component Notice: SQLite

- **Component**: SQLite Amalgamation (`sqlite3.c`, `sqlite3.h`)
- **Version**: `3.54.1` (`3540100`)
- **Upstream URL**: `https://www.sqlite.org/2026/sqlite-amalgamation-3540100.zip`
- **License**: Public Domain (SQLite source code is dedicated to the public domain by its authors; see header of `sqlite3.c` and https://www.sqlite.org/copyright.html)
- **Modifications**: None (verbatim upstream amalgamation files extracted from official release archive)
- **Checksums (SHA-256)**:
  - `sqlite-amalgamation-3540100.zip`: `0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9`
  - `sqlite3.c`: `0c657666d819f261cc4007526ad57e1669de9949df7a8ea847aa284a2bf0ee52`
  - `sqlite3.h`: `d6c84557261893439b341d2e6c35187ae3ea24fbfd843ad94616f72d89242b8c`
- **Role in proj62**: Embedded transactional storage engine used by `src/core/` (Member B) for atomic WAL-backed content, revision, audit event, checkpoint, ReadSet, and derived knowledge persistence.
