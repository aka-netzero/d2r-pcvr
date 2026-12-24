# Request: find why D2RLoader refuses this PC's TCP/IP join to my D2R-PCVR game

## Background

I'm hosting a D2R VR game (D2R-PCVR fork, D2RLoader TCP/IP). Your machine is the client. The connection reaches me, but my D2RLoader refuses it:

```
[2026-12-23 22:32:08.392] [WARN] TCP/IP environment admission denied: client=2 reason=selected gameplay data mismatch identity="" expected="6c9413854548d5bb44274d0fe0428c41248280d3e69262431f59b922405227d5" actual="aad2a962db2ff4506bc454a5bf761fada36daab477e71e8a225fbba0ec238d2e".
```

`expected` is my hash and `actual` is yours. The network and port 4000 are fine. The refusal isn't about the plugin version or build either; those have their own messages. Our gameplay tables differ. The mod has no table files of its own, so the cause should be one of these:

1. A different D2R game build or store.
2. Different D2RLoader game-rule settings.
3. A different D2RLoader version.

## My setup (the host)

- D2R version: `3.3.93787` (build 93787), **Steam**
- D2RLoader `v1.4.1-beta`, D2RCore `v1.4.1-beta`
- Plugin: `D2R PCVR 0.4.3`, launched with `-mod D2R-PCVR`
- `Setup checksum: XSP0`

Fingerprint groups (SHA-256):

| Group | SHA-256 |
|---|---|
| environment | fe72b76d16a8d178cf7baa42055baebbf0571a6b6d31189c32293c73fe5bd656 |
| contract | a868b958f153ee5d0468de0d220c279c21c816433990f86d83bb3dc683f9cce4 |
| excel-code | b7f191b8a27a8cd966a8866e5096fef259430c9695f903939789b0d88d6f204f |
| excel-table | 2f77456715c90dd1349440815a5d4f5e431483be9299e9c1564af63f30b7cd1c |
| mod | bf2e80e9f4af7c9b6df8a1e4e8456f1beacaeec6d362efde103d44ab322b1f18 |
| setting | 4627d510eaf46a9995cc80d4fd164d75625676f2940dc0e0110e5b2a84956991 |
| shared-plugin | a92a15a34ca5525721f8c77d9d87814b80b9abb402ce208cadabaf8f2dd8afdf |
| memory-patch | `<none>` |
| string-catalog | 3f547252435ee0519a9b8925af249b1c5d7ceec16cebd6fe0e66d7c9b4a17c31 |

Settings in `<D2R folder>\d2rloader\config\d2rloader.toml` that affect gameplay:

```toml
[d2rcore.game_rules]
aura_enchanted_selection = "3.2"
bind_demon_curse_selection = "3.2"
shared_stash_gold_per_tab = 2500000
item_percent_stat_fix = true
larzuk_magic_socket_cap = 2
retail_34_regeneration = true

[d2rcore.items]
maximum_sockets = true
relocate_blocked_monster_drops = true

[d2rcore.stash]
add_shared_tabs = 40
set_materials_limit = 99
use_shared_gold_for_payments = true

[d2rcore.player]
enable_respec = false
drop_mercenary_equipment_on_hire = true
```

## Please do the following on your machine

1. Open `<D2R folder>\d2rloader\logs\d2rloader.log` from the session where the join failed, or launch the game once and try again. Report:
   - `D2R version:` and whether it's Steam or Battle.net
   - The `D2RLoader v...` line and the `[PLUGIN] D2R PCVR ...` line
   - The whole `[FINGERPRINT]` table and the `Setup checksum` line
   - The `Settings:` block from Phase 5
   - Any line containing `admission`, `mismatch` or `EnvironmentMismatch`
2. Compare your fingerprint groups with mine above, and say which ones differ.
3. Compare your `<D2R folder>\d2rloader\config\d2rloader.toml` with my settings above, and list every gameplay key that differs, including any that are missing on your side.
4. Don't change anything yet. Send me the comparison first.
5. If only settings differ: with the game closed, set the differing keys to my values, back up the file first, then launch and report the new `Setup checksum`. It should become `XSP0`.
6. If the D2R build or D2RLoader version differs, just report it. We need to agree on a version before changing anything.

Send back the raw lines from steps 1-3, not a summary, written to a file, so I can compare them directly.
