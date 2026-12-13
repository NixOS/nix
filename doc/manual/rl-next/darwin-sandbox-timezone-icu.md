---
synopsis: The Darwin sandbox can read the time zone database and ICU data
prs: [17018]
---

On macOS, `/usr/share/zoneinfo` is a symlink into `/private/var/db/timezone`, and the sandbox checks the symlink target too, so the existing rule for `/usr/share/zoneinfo` had no effect.
Builds can now read `/private/var/db/timezone`, and `tzset()` with `TZ=Europe/Vienna` or another zone name no longer falls back to UTC.
`/etc/localtime` is still denied, so UTC remains the default zone.

Builds can also read `/usr/share/icu`, where CoreFoundation loads its ICU data from.
Programs that format numbers or dates through CoreFoundation, such as `dumpcap -D`, crashed without it.
