# Review: `runtime/deferred-persistent-mmap` (Passe 2)

- **Branche** : `runtime/deferred-persistent-mmap`
- **Tip examiné** : `63c7f22df` (basé directement sur `upstream/main` `44f27b6a0`)
- **Delta depuis la Passe 1 (`faa196dbc` -> `63c7f22df`)** : `runtime, skc: address Pass 1 review findings on deferred persistent heap` (9 fichiers, +273/-51).
- **Vérification locale** :
  - Compilation et exécution de `skiplang/prelude/runtime/tests/deferred_persistent_heap.c` (`-fsanitize=undefined -fsanitize-trap=all`) et `persistent_mapping_identity.c` : OK (`Deferred persistent heap checks: OK`, `mapping-identity: OK`).
  - Inspection de `AsmOutput.sk:3335-3395`, `const.sk:235,323` et `lower.sk:218-225` : confirme que `store.addr` est directement `ConstantGlobalSingleton`, que `%addr` (GEP calculé par `llvmGetAddr` ligne 3343) est identique entre `SKIP_Obstack_store` et `SKIP_register_const_slot`, et que le bloc `if` s'exécute désormais après les deux bras du `match`.
  - Inspection de l'historique `git show 3cfbcac87` (`unsafe_new_const_mode`) : confirme que ce mode ne visait que la modification d'une constante existante et qu'aucun appelant ne subsiste dans le dépôt ; le contrôle de borne `pconsts_count >= *pconsts_len` dans `sk_new_const_slot` élimine une lecture OOB sans régression de contrat.
  - CI du fixer passée sur `63c7f22df` (transition `testing 63c7f22df` -> `to-review 63c7f22df`), incluant `deferredPersistentHeap` avec les nouvelles constantes dynamiques `kDyn*` sur les deux backends (`reactive` et `--no-incremental-backend`).
- **Verdict** : **`to-pull`** — les 8 points de la Passe 1 sont tous correctement corrigés et aucun point bloquant ne subsiste.

---

## Vérification des points de la Passe 1

| # | Sévérité | Point (Passe 1) | Statut | Vérification sur `63c7f22df` |
|---|---|---|---|---|
| 1 | Critique | `SKIP_register_const_slot` code mort dans `AsmOutput.sk` + constantes dynamiques dans `tests.sk` | Corrigé | `AsmOutput.sk:3385-3394` déplace l'appel après le `match` (couvrant `SKIP_Obstack_store` et `store`) avec garde `ConstantGlobalSingleton`. `tests.sk:3068-3195` ajoute `kDynLabels`, `kDynOuter`, `kDynPair`, `kDynNums` (`.map(...)`) vérifiés par `Runtime.phys_eq` après reload sur les deux backends. |
| 2 | Haute | État partiellement rebindé + exception attrapable sur `ERROR_CHANGING_CONST` | Corrigé | `consts.c:244-270` valide toutes les constantes en passe 1 avant toute mutation de slot en passe 2, déverrouille et appelle `exit(ERROR_CHANGING_CONST)`. Testé sur divergence en slot #2 (`deferred_persistent_heap.c:365-387`). |
| 3 | Haute | Fuite ~128 GiB VA et risque d'écrasement par `MAP_FIXED` | Corrigé | `sk_trim_anon_tail` (`palloc.c:1851-1861`) `munmap` les queues inutilisées avant `sk_create_mapping`/`sk_load_mapping` et enregistre les préfixes conservés ; `sk_check_no_bootstrap_overlap` garde les 4 `mmap(..., MAP_FIXED, ...)` (`palloc.c:1076,1149,1223,1357`). Vérifié dans `deferred_persistent_heap.c:234-237`. |
| 4 | Moyenne | Absence de vérification du nombre de constantes au reload | Corrigé | `size_t pconsts_count` ajouté à `file_mapping_t` (`palloc.c:799`), exposé via `pconsts_len`, renseigné dans tous les chemins de création et vérifié dans `sk_new_const_slot` (`consts.c:50-56`) et les deux chemins reload (`consts.c:189-197,234-242`). Tests mismatch 5-vs-2 et 5-vs-0 ajoutés. |
| 5 | Moyenne | UB comparaison relationnelle de pointeurs dans `sk_is_bootstrap_heap` | Corrigé | `intern.c:399-407` compare désormais en `uintptr_t`. |
| 6 | Moyenne | Verrou global absent au reload et précondition mono-thread | Corrigé | `consts.c:188-198,222-269` tiennent `sk_global_lock()` avec `sk_global_unlock()` avant chaque sortie/exit. Précondition mono-thread documentée dans `Runtime.sk:46-48` et `tooling-and-ffi.md:221`. |
| 7 | Moyenne | Re-exec macOS `sk_disable_aslr` et contrainte `@no_alloc` de `SKIP_disable_runtime_cli_args` | Corrigé | Documentés explicitement dans `Runtime.sk:51-53` et `tooling-and-ffi.md:221`. |
| 8 | Basse | `__attribute__((weak))` et `capacity` en mode reload | Corrigé | `__attribute__((weak))` ajouté dans `runtime_cli_default.c:15` ; `invariant(create, ...)` ajouté dans `Runtime.sk:61-65` ; précédence `capacity` > `SKIP_CAPACITY` > `64G` documentée. |

---

## Points validés (bloquants)

Aucun.

---

## Remarque mineure non bloquante (suivi éventuel)

- **[Basse / défensif] `palloc.c:1021-1027` (`sk_ranges_overlap`)** : sur un fichier corrompu avec `capacity` proche de `UINTPTR_MAX`, `a_start + a_len` peut wrapper. Sans impact pratique car le `mmap(..., MAP_FIXED, ...)` qui suit échoue immédiatement en `EINVAL` (`ERROR_MAPPING_FAILED`) sans rien écraser.

---

## Faux positif écarté (Passe 2)

- **Régression supposée de `unsafe_new_const_mode` sur `pconsts_count >= *pconsts_len`** (`mistral` #1) : faux positif — avant ce correctif, dépasser la taille de `*pconsts` effectuait une lecture hors bornes `(*pconsts)[pconsts_count]` suivie d'un appel à `SKIP_isEq` sur une valeur arbitraire. L'historique (`3cfbcac87`) confirme que `unsafe_new_const_mode` ne concerne que les valeurs divergentes à l'intérieur de la table existante, et il n'existe plus aucun appelant dans le dépôt.

---

## Points par modèle (Passe 2)

- **`vertex_ai/gemini-4-neon`** : les 8 points de la Passe 1 sont corrigés ; seule remarque non bloquante sur le wrap théorique dans `sk_ranges_overlap` ; verdict **`to-pull`**.
- **`azure_ai/claude-opus-5-5`** : les 8 points de la Passe 1 sont corrigés ; remarques non bloquantes sur `sk_ranges_overlap` et `MAP_FIXED_NOREPLACE` (préexistant) ; vérification demandée sur `ConstantGlobalSingleton` et CI des deux backends (confirmée) ; verdict **`to-pull`**.
- **`mistral/mistral-large-4`** : les 8 points de la Passe 1 sont corrigés ; 1 point `unsafe_new_const_mode` écarté après vérification (`3cfbcac87`) et 1 remarque défensive non bloquante sur `sk_ranges_overlap`.
