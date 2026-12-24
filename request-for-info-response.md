# Response from the client machine: raw lines, nothing changed

Log: `<D2R folder>\d2rloader\logs\d2rloader.log`, session of 2026-12-23 22:30 (the failed join at 22:32). Addresses masked.

## Summary of the differences

- **D2R build differs: mine is `3.4.95041` (build 95041), yours is `3.3.93787`.** Both are Steam.
- D2RLoader / D2RCore are the same: `v1.4.1-beta`. The plugin is the same: `D2R PCVR 0.4.3`.
- Fingerprint groups that differ: **environment, excel-table, string-catalog**. These follow from the game build.
  Same: contract, excel-code, mod, setting, shared-plugin, memory-patch (none).
- Setup checksum: mine `D1JX`, yours `XSP0`.
- d2rloader.toml: every gameplay key you listed has the same value here, and none is missing (the `setting` fingerprint matches too).
  Your list leaves out `[d2rcore.gold] enabled = false` and `[d2rcore.shop] stock_refresh_enabled = false`. They are shown below in case they're on for you.
- Extra on my side: the global plugin `D2R Rooms 0.9.17 [global]`. The shared-plugin hash still matches yours.

Per step 6 (the D2R build differs), nothing was changed. We need to be on the same D2R build: Steam updated mine to 3.4.95041.

## Step 1: log lines
```
﻿[2026-12-23 22:30:01.035] [INFO] D2RLoader v1.4.1-beta (Release, Release) started.
[2026-12-23 22:30:01.190]           ├ [BUILD]      D2R version: 3.4.95041 (build 95041 from D2R.exe).
[2026-12-23 22:30:01.190]           ├ [BUILD]      Loaded static build configuration for content root 34c3fd6ba0b992a74207525e9505c496.
[2026-12-23 22:30:01.191]           ├ [INFO]       Configuration synchronized.
[2026-12-23 22:30:01.191]           ├ [INFO]       Steam launch detected.
[2026-12-23 22:30:01.192]           └ [DONE]       Done in 0 ms.
[2026-12-23 22:30:01.529]           ├ [INFO]       D2RCore v1.4.1-beta (Release) loaded.
[2026-12-23 22:30:03.020]           │  ├ [PLUGIN]     D2R PCVR 0.4.3 by bearstonem [mod]
[2026-12-23 22:30:03.020]           │  ├ [PLUGIN]     Plugin files handled: 2 of 2.
[2026-12-23 22:30:03.032]           │  ├ [PLUGIN]     D2R Rooms 0.9.17 by D2R Rooms [global]
[2026-12-23 22:30:03.032]           │  ├ [PLUGIN]     Plugin files handled: 1 of 1.
[2026-12-23 22:30:12.152] [FINGERPRINT] Multiplayer environment fingerprint:
[2026-12-23 22:30:12.152] [FINGERPRINT]   +------------------+-------------+--------+------------+------------------------------------------------------------------+
[2026-12-23 22:30:12.152] [FINGERPRINT]   | Group            | Coverage    | Policy | Components | SHA-256                                                          |
[2026-12-23 22:30:12.152] [FINGERPRINT]   +------------------+-------------+--------+------------+------------------------------------------------------------------+
[2026-12-23 22:30:12.152] [FINGERPRINT]   | environment      | Complete    |      4 |        208 | 7ef3b327190e387c4869aa8094d1b447a2e91ed7c8987f2bc826b85861b3f730 |
[2026-12-23 22:30:12.152] [FINGERPRINT]   +------------------+-------------+--------+------------+------------------------------------------------------------------+
[2026-12-23 22:30:12.152] [FINGERPRINT]   | contract         | Complete    |      4 |          3 | a868b958f153ee5d0468de0d220c279c21c816433990f86d83bb3dc683f9cce4 |
[2026-12-23 22:30:12.152] [FINGERPRINT]   | excel-code       | Complete    |      4 |         12 | b7f191b8a27a8cd966a8866e5096fef259430c9695f903939789b0d88d6f204f |
[2026-12-23 22:30:12.152] [FINGERPRINT]   | excel-table      | Complete    |      4 |        180 | 46d8964d61d4286aaf407a31177b2c0690e96f409e9dac47d5a86923c7d578ed |
[2026-12-23 22:30:12.152] [FINGERPRINT]   | mod              | Complete    |      4 |          1 | bf2e80e9f4af7c9b6df8a1e4e8456f1beacaeec6d362efde103d44ab322b1f18 |
[2026-12-23 22:30:12.152] [FINGERPRINT]   | setting          | Complete    |      4 |          8 | 4627d510eaf46a9995cc80d4fd164d75625676f2940dc0e0110e5b2a84956991 |
[2026-12-23 22:30:12.152] [FINGERPRINT]   | shared-plugin    | Complete    |      4 |          2 | a92a15a34ca5525721f8c77d9d87814b80b9abb402ce208cadabaf8f2dd8afdf |
[2026-12-23 22:30:12.152] [FINGERPRINT]   | memory-patch     | Complete    |      4 |          0 | <none>                                                           |
[2026-12-23 22:30:12.152] [FINGERPRINT]   | string-catalog   | Complete    |      4 |          2 | e131e70c78bedc3f2e177d88421300c615d1da223b24f9fe4d9718d507567e5c |
[2026-12-23 22:30:12.152] [FINGERPRINT]   +------------------+-------------+--------+------------+------------------------------------------------------------------+
[2026-12-23 22:30:12.152] [FINGERPRINT] Setup checksum: D1JX (SHA-256 6865d86e355a4e6f28dd1ca854b56715ccf8f7786c839e649f9843e7493722c2). Calculated in 920 ms.

[2026-12-23 22:30:01.201]           ├ [CONFIG]     Settings:
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.items.show_ground_sockets               disabled
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.items.display_item_levels               disabled
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.items.item_stat_ranges                  enabled
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.items.maximum_sockets                   enabled
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.player.enable_respec                    disabled
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.stash.set_materials_limit               99
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.stash.add_shared_tabs                   40
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.game_rules.aura_enchanted_selection     3.2
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.game_rules.bind_demon_curse_selection   3.2
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.game_rules.shared_stash_gold_per_tab    2500000
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.game_rules.item_percent_stat_fix        enabled
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rcore.game_rules.retail_34_regeneration       enabled
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rloader.text_locale                           <none>
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rloader.audio_locale                          <none>
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rloader.advanced.allow_global_extensions      enabled
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rloader.advanced.allow_mod_extensions         enabled
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rloader.advanced.ask_before_mod_extensions    enabled
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rloader.advanced.trusted_mods                 0 mod folders
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rloader.default_mod                           <none>
[2026-12-23 22:30:01.201]           │  ├ [CONFIG]     d2rloader.launch_arguments                      <none>
[2026-12-23 22:30:01.201]           │  └ [CONFIG]     d2rloader.developer.enable_console              disabled
[2026-12-23 22:30:01.305]           ├ [INFO]       Mod plugin and patch files hashed: 2 of 2.

[2026-12-23 22:32:03.890] [WARN] TCP/IP environment rejected by host: client=0 reason=selected gameplay data mismatch identity="" expected="6c9413854548d5bb44274d0fe0428c41248280d3e69262431f59b922405227d" actual="aad2a962db2ff4506bc454a5bf761fada36daab477e71e8a225fbba0ec238d2".
[2026-12-23 22:32:03.891] [WARN] Game error screen: reason=36 (D2RLoaderEnvironmentMismatch) string_id=47216 game_id="" game_name="" address="<masked>" port=4000 joined=false session_ended=false duration_ms=324.
```

## Step 2: fingerprint comparison

| Group | Mine | Yours | Same? |
|---|---|---|---|
| environment | 7ef3b327190e387c4869aa8094d1b447a2e91ed7c8987f2bc826b85861b3f730 | fe72b76d16a8d178cf7baa42055baebbf0571a6b6d31189c32293c73fe5bd656 | **NO** |
| contract | a868b958f153ee5d0468de0d220c279c21c816433990f86d83bb3dc683f9cce4 | a868b958f153ee5d0468de0d220c279c21c816433990f86d83bb3dc683f9cce4 | yes |
| excel-code | b7f191b8a27a8cd966a8866e5096fef259430c9695f903939789b0d88d6f204f | b7f191b8a27a8cd966a8866e5096fef259430c9695f903939789b0d88d6f204f | yes |
| excel-table | 46d8964d61d4286aaf407a31177b2c0690e96f409e9dac47d5a86923c7d578ed | 2f77456715c90dd1349440815a5d4f5e431483be9299e9c1564af63f30b7cd1c | **NO** |
| mod | bf2e80e9f4af7c9b6df8a1e4e8456f1beacaeec6d362efde103d44ab322b1f18 | bf2e80e9f4af7c9b6df8a1e4e8456f1beacaeec6d362efde103d44ab322b1f18 | yes |
| setting | 4627d510eaf46a9995cc80d4fd164d75625676f2940dc0e0110e5b2a84956991 | 4627d510eaf46a9995cc80d4fd164d75625676f2940dc0e0110e5b2a84956991 | yes |
| shared-plugin | a92a15a34ca5525721f8c77d9d87814b80b9abb402ce208cadabaf8f2dd8afdf | a92a15a34ca5525721f8c77d9d87814b80b9abb402ce208cadabaf8f2dd8afdf | yes |
| memory-patch | <none> | <none> | yes |
| string-catalog | e131e70c78bedc3f2e177d88421300c615d1da223b24f9fe4d9718d507567e5c | 3f547252435ee0519a9b8925af249b1c5d7ceec16cebd6fe0e66d7c9b4a17c31 | **NO** |

## Step 3: d2rloader.toml gameplay keys (raw, mine)
```toml

[d2rcore.game_rules]
aura_enchanted_selection = "3.2"
bind_demon_curse_selection = "3.2"
shared_stash_gold_per_tab = 2500000
item_percent_stat_fix = true
larzuk_magic_socket_cap = 2
retail_34_regeneration = true

[d2rcore.items]
show_ground_sockets = false
floor_item_display_limit = 32
display_item_levels = false
item_stat_ranges = true
item_stat_ranges_always = false
maximum_sockets = true
relocate_blocked_monster_drops = true

[d2rcore.gold]
enabled = false
pickup_range_percent = 100
stationary_pickup = true
stationary_just_dropped_delay_ms = 150
stationary_default_delay_ms = 50
direct_pickup_retry_cooldown_ms = 150

[d2rcore.player]
enable_respec = false
always_enable_rotw_legacy_graphics_keybind = false
drop_mercenary_equipment_on_hire = true

[d2rcore.stash]
add_shared_tabs = 40
set_materials_limit = 99
use_shared_gold_for_payments = true

[d2rcore.shop]
stock_refresh_enabled = false
stock_refresh_price = 0
stock_refresh_price_per_level = 0
```
