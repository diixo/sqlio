# SQL Logic Test files (ADR-0009 layer 2; roadmap M4-11b)

A subset of the SQL Logic Test suite, kept in the repository byte for byte as published (owner decision, 2026-12-22, amending ADR-0009's "fetched, not copied" for this subset). `tests/conformance/slt_test.cpp` runs them on sqlite-mt and compares with the results the files record; `tests/conformance/manifests/slt.txt` lists the counts and every expected difference with its reason.

## Source

- Upstream: sqllogictest by D. Richard Hipp, https://www.sqlite.org/sqllogictest (fossil). Its server refused automated requests when this subset was taken, so the files come from the GitHub mirror `gregrahn/sqllogictest`, commit `c93ac416f05635ff5cc490009add936d9753d01d` (2026-10-08), directory `test/`, with the same relative paths here.
- Licence: the program's driver `src/sqllogictest.c` states "This program is free software. As far as the author is concerned, you can redistribute it and/or modify the code as you see fit. No attribution is required", offering GPL, BSD, MIT or CC0 at the user's choice; its SQLite engine `src/slt_sqlite.c` carries a GNU GPL version 2 notice instead. The test scripts carry no notice of their own: that they may be redistributed under the driver's terms is the project's reading, to be confirmed by the owner (or legal) before a release. No code of sqllogictest is copied into this repository: `tests/conformance/slt_runner.cpp` reimplements its behaviour.
- Not included: `test/index/` (indexes, M6), `test/random/aggregates`, `groupby` and `select` (aggregates, GROUP BY and joins, later milestones) and `test/random/expr` beyond the first ten files in name order. `sqlite_mt_slt` runs any SLT file, for instance the whole `random/expr` of a checkout of the mirror at the commit above.

## Files and SHA-256

| File | Bytes | SHA-256 |
|---|---:|---|
| `evidence/in1.test` | 14926 | `83d8958a4f86de196a0756e548f24c71db6edf2679d70393d546d542c84fc2fd` |
| `evidence/in2.test` | 5231 | `2002fcdee665882916dea3de6172ba0ae9b5aae704d661d8f7daa810e1222383` |
| `evidence/slt_lang_aggfunc.test` | 8368 | `2a9d602e33c76766cba21d2f9a0e6ffda286f76445950ab187b544276c37abc9` |
| `evidence/slt_lang_createtrigger.test` | 8085 | `9ec9d0b25990c213ba79cc75d21f7ecf8fd24978de72a747292fbeaa0463d18a` |
| `evidence/slt_lang_createview.test` | 2945 | `027aa3ca2c07667f457e454a1a919e797eb4c9430b706cdac58e00795efdb42e` |
| `evidence/slt_lang_dropindex.test` | 621 | `a593521aabf323073d3c82d073ab4d0b3927f1d5eb3d6557831278737b6be44a` |
| `evidence/slt_lang_droptable.test` | 1102 | `4f4ecbc72c6a6d82b5cf54b2905431256ca8a901ff861c82d8d8b6a58ffef04b` |
| `evidence/slt_lang_droptrigger.test` | 1020 | `e0c3a8b2a796649ea4d4961345793338b3f593e117f10056104f17289f84f6c2` |
| `evidence/slt_lang_dropview.test` | 1149 | `b57fde4c9d87bda2aa71c52c0fc45c0484e6fea68aae112dafc213feaecdf087` |
| `evidence/slt_lang_reindex.test` | 1475 | `675a78909e606c372e5a5e33d4ae098fac2e9d1e87fde6d181fdf16e4a0e706b` |
| `evidence/slt_lang_replace.test` | 1237 | `4c385d89f22e3e168a3f2e173d2fcd69faf13ca51942e9687e0d0207d0052ed9` |
| `evidence/slt_lang_update.test` | 5642 | `75c0dd5cc3ea56d33f584b7a8fdaa1fc362bb004deca9b0a519422decf5e2de2` |
| `random/expr/slt_good_0.test` | 1966740 | `90af1bebe0f8320c0221907bd7bcf1942c5bdf9ba9cf95642fe851136b9db42c` |
| `random/expr/slt_good_1.test` | 1252352 | `1e0f2e3cfe0dd1458820bc815b0a551227d48288370399d7d5006143186149ed` |
| `random/expr/slt_good_10.test` | 2110620 | `f0ec1e12e6541383da51eb3d6381fa4b03a19ed485720457ccf4591d8c4f6c47` |
| `random/expr/slt_good_100.test` | 2123716 | `b3ee1b79389234775e9a7b9a5f9a1f329147ec9ddeb585ed994f33ad2af80a01` |
| `random/expr/slt_good_101.test` | 2116248 | `1472f107bdd35b7bdb26f9a5cff74970deedbe66d7ef493fc210e7ea51a4d521` |
| `random/expr/slt_good_102.test` | 2141911 | `7b35aaf415f48e24752cb05d2384e93208fb9494f4f33926fb963a68930c0535` |
| `random/expr/slt_good_103.test` | 2118294 | `7615fb9644f21f00c3de7caaf0a386d302a139a60f5d4869bdb2064355106596` |
| `random/expr/slt_good_104.test` | 2088995 | `a5b2ae4cf6db7f7d70c946e679b893ee2033584be908fb33665d7495da840f05` |
| `random/expr/slt_good_105.test` | 2092315 | `cf1ee4ea8c0d922a8790352b9cd2f40e3c0d2c2a68451f6bdcc91f123a29bb54` |
| `random/expr/slt_good_106.test` | 2118635 | `226fcf2530b699949e06fef7105c7cd2701bf60107b5fab88ab81e7b0d78ebb6` |
| `select1.test` | 257999 | `e93b83d64d06f78aee0e690455b6c604e86ad9a339f77d927a782cefb6b0e1d5` |
| `select2.test` | 238643 | `a8ecc3d206c4d4b2cd6a154c18999e558ec97168cd7e327a4369e23aaf31be64` |
| `select3.test` | 855728 | `d5c321683bfe903c9be95ebe80a8d23da4d8f4a39193b2087dbc34cb4e137623` |
| `select4.test` | 1194685 | `155ff6bb9bbf7c2dcf1e5659bb1688dec5dab58126f8dc66d23dcae6df43f59e` |
| `select5.test` | 702577 | `049a5d0bf90999c56db2d5880ef28febdc88906526f87069cc96af9f84c99869` |

27 files, 23431259 bytes. `SltFilesTest.TheFilesAreThePublishedOnes` checks these hashes.
