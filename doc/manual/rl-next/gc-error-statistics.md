---
synopsis: Fix incorrect statistics after a GC failure
issues: [10607]
---

Previously, if the GC process encountered a fatal error when using the daemon, the client printed bogus GC statistics with zero paths removed.
This is fixed by appending progress to the error message.
