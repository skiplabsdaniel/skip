# Review: `runtime/deferred-persistent-mmap` (Passe 1)

- **Branche** : `runtime/deferred-persistent-mmap`
- **Tip examiné** : `26dd4fc80` (basé directement sur `upstream/main` `44f27b6a0`, 3 commits : `233c098e2`, `4ae52be26`, `26dd4fc80`)
- **Vérification locale** :
  - Compilation et exécution de `skiplang/prelude/runtime/tests/deferred_persistent_heap.c` (`-fsanitize=undefined -fsanitize-trap=all`) et `persistent_mapping_identity.c` : OK.
  - Inspection de l'IR LLVM émis par `skc --no-incremental-backend --emit llvm-ir` sur des constantes littérales vs calculées au runtime (`.map(...)`) : confirme que `tests.sk` replie entièrement ses 4 constantes dans `.rodata` sur le backend séquentiel et que l'appel `@SKIP_register_const_slot` dans `AsmOutput.sk:3384-3392` n'est jamais émis pour les constantes runtime (`lower.sk:218` abaisse `SetField` en `ObstackStore`, qui prend le premier bras du `match` à `AsmOutput.sk:3364`).
  - Vérification directe de chaque point remonté par les trois modèles (`vertex_ai/gemini-4-neon`, `azure_ai/claude-opus-5-5`, `mistral/mistral-large-4`) sur `palloc.c`, `consts.c`, `intern.c`, `runtime64_specific.cpp`, `Exception.sk`, `const.sk`, `lower.sk`, `AsmOutput.sk` et `reactive/Emit.sk`.
- **Verdict** : **`reviewed` (points à corriger)** — 1 point Critique, 2 points Haute, 4 points Moyenne et 1 point Basse validés.

---

## Points validés (à corriger)

### 1. [Critique — Backend séquentiel cassé] `SKIP_register_const_slot` est du code mort dans `AsmOutput.sk` (masqué par le constant-folding dans `tests.sk`)
- **Localisation** : `skiplang/compiler/src/AsmOutput.sk:3363-3393`, `skiplang/compiler/src/lower.sk:210-228`, `skiplang/compiler/tests/tests.sk:3064-3067`
- **Origine** : vérification directe de l'audit du backend séquentiel (`azure_ai/claude-opus-5-5` H4 ; confirmé par l'IR LLVM généré par `skc --no-incremental-backend --emit llvm-ir`).
- **Scénario d'échec** :
  1. `const.sk:308-324` émet `nonObstackVal = Intern(...)` puis `SetField{value => nonObstackVal.id, obj => globals}`.
  2. `lower.sk:218` abaisse tout `SetField` en `ObstackStore`.
  3. Dans `AsmOutput.sk:3363-3393`, pour `orig = ObstackStore`, `t.kind = GCPointerScalarKind _` et `storeValue = Intern _` (`isConstant() == false`, `IR.sk:605`), le `match` entre systématiquement dans le premier bras (`call void @SKIP_Obstack_store(ptr %..., ptr %...)`, lignes 3364-3375) et **n'atteint jamais** le second bras (`| (_, _, _) ->`, lignes 3376-3393) où `if ((storeValue is Intern _) && ...)` a été ajouté.
  4. Le test `deferredPersistentHeap` de `tests.sk` n'a pas détecté ce bug parce que ses 4 constantes (`kLabels`, `kOuter`, `kPair`, `kNums`) sont des littéraux purs repliés dans `.rodata` (`@.image.*`, 0 appel à `@SKIP_intern`) par le backend séquentiel.
  5. Conséquence : sous `--no-incremental-backend`, aucune constante GC-pointer calculée au runtime (ex. `Array["alpha", "beta"].map(x -> x + "!")`) n'est enregistrée dans `mconst_slots` ni rebindée après `Runtime.openPersistentHeap` (`Runtime.phys_eq` échoue au reload et les globaux restent sur le tas bootstrap `PROT_READ`).
- **Correctif proposé** :
  1. Déplacer le bloc `if ((storeValue is Intern _) && (t.kind is GCPointerScalarKind _) && optinfo.f.name.endsWith(LowerConst.kInitializeConstSuffix))` immédiatement **après** la fermeture du `match` (après `AsmOutput.sk:3393`) afin qu'il soit émis aussi après `SKIP_Obstack_store` (ou idéalement remplacer `@SKIP_intern` + `@SKIP_register_const_slot` par `@SKIP_intern_const` lorsque l'adresse du slot est disponible). Vérifier également que le store cible bien le singleton global.
  2. Ajouter dans `deferredPersistentHeap` (`skiplang/compiler/tests/tests.sk`) au moins une constante calculée au runtime non repliable en `.rodata` (ex. `const kDynLabels: Array<String> = Array["alpha", "beta"].map(x -> x + "!");` et un tuple calculé), et vérifier `Runtime.phys_eq` après `--init` et `--data` sur les deux backends (`reactive` et `--no-incremental-backend`).

### 2. [Haute — Intégrité d'état] État partiellement rebindé si `ERROR_CHANGING_CONST` est attrapé en reload
- **Localisation** : `skiplang/prelude/runtime/consts.c:199-214`, `skiplang/prelude/runtime/palloc.c:1877`
- **Modèles** : `vertex_ai/gemini-4-neon` (#2), `azure_ai/claude-opus-5-5` (C1 / #3)
- **Scénario d'échec** : Dans le vrai runtime Skip (`skiplang/prelude/src/core/language/Exception.sk:173-176`), `SKIP_throw_cruntime(code)` lance une exception Skip `CRuntimeError(code)` attrapable par `try/catch` (le stub `deferred_persistent_heap.c:30` appelle `_exit(code)`, ce qui masque ce comportement). Or, quand `sk_rebind_consts_for_persistent_heap(0)` s'exécute, `sk_load_mapping` et `sk_protect_bootstrap_mapping` ont déjà basculé de façon irréversible `ginfo`/`binfo`/`pconsts`/`sk_bootstrap_*` et protégé les tas bootstrap en `PROT_READ`. Si la constante `i > 0` diverge et que l'appelant attrape `CRuntimeError(ERROR_CHANGING_CONST)` :
  - `Runtime.isPersistentHeapOpen()` vaut `true`,
  - les slots `0..i-1` pointent vers `pconsts` mais `i..mconsts_count-1` pointent encore vers le tas bootstrap `PROT_READ`,
  - `pconsts_count` reste à `0` et `mconsts`/`mconst_slots` ne sont jamais libérés.
- **Correctif proposé** :
  1. Faire une première passe de validation complète de toutes les constantes (`SKIP_isEq`) avant toute mutation de `*(mconst_slots[i])`.
  2. Sur divergence avec `!unsafe_new_const_mode`, appeler `exit(ERROR_CHANGING_CONST)` plutôt que `SKIP_throw_cruntime` (cohérent avec `exit(ERROR_MAPPING_MEMORY)` ligne 194 et tous les autres échecs irréversibles de `sk_open_persistent_heap`).

### 3. [Haute — Espace virtuel & `MAP_FIXED`] Fuite de ~128 GiB d'espace virtuel et risque d'écrasement silencieux du bootstrap par `MAP_FIXED`
- **Localisation** : `skiplang/prelude/runtime/palloc.c:1020-1027`, `1156-1162`, `1045`, `1189`, `1320`, `1809-1875`
- **Modèles** : `vertex_ai/gemini-4-neon` (#6), `azure_ai/claude-opus-5-5` (C2, M5)
- **Scénario d'échec** :
  1. En mode anonyme initial, `sk_create_mapping(NULL, 64G)` et `sk_create_blob_mapping(NULL, 64G)` réservent chacun 64 GiB via `mmap(NULL, ...)` (128 GiB de VA au total). `sk_protect_bootstrap_mapping` ne protège que `[base, prot_len)` et ne libère jamais la queue inutilisée `[base + prot_len, base + initial)`, ce qui fuit ~128 GiB de VA pour toute la durée du processus (casse sous `RLIMIT_AS` ou sur Linux arm64 39-bit VA = 512 GiB).
  2. `sk_create_mapping` / `sk_load_mapping` mappent le fichier à `BOTTOM_ADDR` / `BLOBS_BOTTOM_ADDR` avec **`MAP_SHARED | MAP_FIXED`**. Si l'un des deux mappings anonymes placés par le noyau chevauche `[BOTTOM_ADDR, BOTTOM_ADDR + cap)` ou `[BLOBS_BOTTOM_ADDR, BLOBS_BOTTOM_ADDR + cap)`, `MAP_FIXED` écrase silencieusement les pages bootstrap avant même que `sk_rebind_consts_for_persistent_heap` ne lise `mconsts[i]`.
- **Correctif proposé** :
  1. Mémoriser `sk_anon_mapping_size` et `sk_anon_blobs_size` lors de la création anonyme.
  2. Dans `sk_open_persistent_heap`, **avant** `sk_create_mapping`/`sk_load_mapping`, `munmap`er la queue inutilisée `[old_base + prot_len, old_base + total_size)` des deux mappings anonymes (les réduisant de 64 GiB à quelques pages) et vérifier explicitement que les préfixes conservés `[old_base, old_base + prot_len)` ne chevauchent ni `[BOTTOM_ADDR, BOTTOM_ADDR + cap)` ni `[BLOBS_BOTTOM_ADDR, BLOBS_BOTTOM_ADDR + cap)` (échouer proprement avec `ERROR_MAPPING_FAILED` en cas de chevauchement).

### 4. [Moyenne — Lecture hors bornes] Absence de vérification du nombre de constantes persistées au reload
- **Localisation** : `skiplang/prelude/runtime/consts.c:191-214`, `skiplang/prelude/runtime/palloc.c:768-795`
- **Modèles** : `vertex_ai/gemini-4-neon` (#9), `mistral/mistral-large-4` (#6)
- **Scénario d'échec** : Si un fichier a été créé avec `0` constante (`*pconsts = sk_palloc(0)`, non-NULL) ou moins de constantes que lors du reload (ex. initialiseur conditionnel appelant `intern(...)` ou harnais C), le test `(*pconsts) == NULL` passe et `(*pconsts)[i]` lit hors bornes dans le segment persistant.
- **Correctif proposé** : Puisque `SK_MAPPING_MAGIC` est déjà monté à `SKPNMP6` dans cette branche, ajouter `size_t pconsts_count;` dans `file_mapping_t` (à côté de `void** pconsts;`), le renseigner dans `sk_persist_consts` et `sk_rebind_consts_for_persistent_heap(1)`, et vérifier `mconsts_count == mapping->pconsts_count` (sortie `ERROR_MAPPING_MEMORY` si différent) avant la boucle de reload.

### 5. [Moyenne — UB C] Comparaison relationnelle de pointeurs d'objets distincts dans `sk_is_bootstrap_heap`
- **Localisation** : `skiplang/prelude/runtime/intern.c:399-406`
- **Modèles** : `vertex_ai/gemini-4-neon` (#7)
- **Scénario d'échec** : `sk_bootstrap_heap_start <= (char*)ptr && (char*)ptr < sk_bootstrap_heap_end` (et idem pour `sk_bootstrap_blobs_*`) applique `<=`/`<` sur des pointeurs issus d'allocations distinctes (GC, obstack, `.rodata`, nouveau mapping persistant), ce qui est un comportement indéfini en C (C11/C23 6.5.8p5), contrairement à `palloc.c:1359-1366` et `intern.c:591` qui convertissent en `uintptr_t`.
- **Correctif proposé** : Convertir `ptr`, `sk_bootstrap_*_start` et `sk_bootstrap_*_end` en `uintptr_t` avant les comparaisons.

### 6. [Moyenne — Synchronisation] Verrou global absent au reload de `pconsts` et précondition mono-thread non documentée
- **Localisation** : `skiplang/prelude/runtime/consts.c:199-214`, `skiplang/prelude/runtime/palloc.c:1820-1878`, `skiplang/prelude/src/Runtime.sk:42-59`
- **Modèles** : `azure_ai/claude-opus-5-5` (H6 / #7), `mistral/mistral-large-4` (#2, #7)
- **Scénario d'échec** :
  1. Contrairement à la branche `is_create` (`consts.c:175`), la branche reload de `sk_rebind_consts_for_persistent_heap` lit `(*pconsts)[i]` et parcourt le graphe persistant (`SKIP_isEq`) sans tenir `sk_global_lock()`, créant une course inter-processus si un autre processus partageant le fichier `MAP_SHARED` déclenche une compaction (`SKIP_palloc_compact_if_needed_sync`).
  2. `sk_open_persistent_heap` remplace `ginfo`/`binfo`/`gmutex` et appelle `mprotect(PROT_READ)` sans documenter l'exigence strictement mono-thread (un worker `parallel_map` ou thread FFI concurrent provoquerait un `SIGSEGV` ou une corruption).
- **Correctif proposé** : Prendre `sk_global_lock()` / `sk_global_unlock()` autour de la passe de validation/rebind en reload (en libérant le verrou avant tout `exit`), et documenter explicitement la précondition mono-thread dans `Runtime.sk` et `tooling-and-ffi.md`.

### 7. [Moyenne — macOS & contrat FFI] Ré-exécution tardive (`sk_disable_aslr`) en milieu de `main()` sur macOS et contrainte `@no_alloc` de `SKIP_disable_runtime_cli_args` non documentées
- **Localisation** : `skiplang/prelude/runtime/palloc.c:1780,1843-1847`, `skiplang/prelude/src/Runtime.sk:42-59`, `skiplang/docs/tooling-and-ffi.md:221`
- **Modèles** : `vertex_ai/gemini-4-neon` (#5), `azure_ai/claude-opus-5-5` (H1 / #2, M4), `mistral/mistral-large-4` (#1)
- **Scénario d'échec** :
  1. Sur macOS arm64 (toujours PIE), un binaire démarré en mode anonyme conserve un slide ASLR non nul. L'appel ultérieur à `Runtime.openPersistentHeap` déclenche `sk_disable_aslr(sk_saved_argv)` (`posix_spawn` avec `POSIX_SPAWN_SETEXEC | SK_POSIX_SPAWN_DISABLE_ASLR`), qui ré-exécute le processus depuis le début de `main()` : tout effet de bord antérieur (sorties stdout/logs, lecture de stdin déjà consommée, création de fichiers, réseau) est rejoué ou perdu.
  2. `SKIP_disable_runtime_cli_args()` est appelé dans `SKIP_memory_init` (`palloc.c:1780`) **avant** `SKIP_new_Obstack()` et `SKIP_initializeSkip()` (`runtime64_specific.cpp:265-268`) : une fonction Skip exportée qui alloue ou lit une `const` plantera immédiatement au démarrage.
- **Correctif proposé** : Documenter explicitement ces deux contraintes dans `Runtime.sk` et `skiplang/docs/tooling-and-ffi.md` (sur macOS, appeler `Runtime.openPersistentHeap` avant tout effet de bord non idempotent en raison d'une possible ré-exécution sans ASLR ; `SKIP_disable_runtime_cli_args` doit être strictement `@no_alloc` et ne lire aucune `const`).

### 8. [Basse — Lien & API `capacity`] `__attribute__((weak))` sur `SKIP_disable_runtime_cli_args`, et comportement `capacity` en mode reload / `--capacity`
- **Localisation** : `skiplang/prelude/runtime/runtime_cli_default.c:15-17`, `skiplang/prelude/src/Runtime.sk:44-59`, `skiplang/prelude/runtime/palloc.c:1857`
- **Modèles** : `vertex_ai/gemini-4-neon` (#8), `azure_ai/claude-opus-5-5` (M4, M6, #8)
- **Scénario d'échec** :
  1. `runtime_cli_default.c` exporte un symbole fort ; sous `--whole-archive` (ELF), `-force_load` (Mach-O) ou liaison directe de `.o`, l'override échoue pour définition multiple.
  2. `Runtime.openPersistentHeap(path){create => false, capacity => Some(c)}` valide `c > 0` puis ignore silencieusement `c`. Par ailleurs, `palloc.c:1857` appelle `parse_capacity(0, NULL)`, ignorant `--capacity` d'`argv` même lorsque la CLI runtime est active.
- **Correctif proposé** : Ajouter `__attribute__((weak))` dans `runtime_cli_default.c` (tout en conservant son membre d'archive dédié) ; documenter (ou vérifier par `invariant`) que `capacity` n'a d'effet qu'avec `create => true`, et préciser dans `tooling-and-ffi.md` la priorité effective en ouverture différée (`capacity` explicite > `SKIP_CAPACITY` > `64G`).

---

## Faux positifs écartés après vérification

- **UAF sur `ginfo->fileName`** (`gemini` #1, `claude` #1) : faux positif — `sk_create_mapping` copie `fileName` dans `mapping->persistent_fileName` (`palloc.c:1230,1240`), `sk_load_mapping` réutilise `ginfo->fileName` déjà stocké dans le fichier, et `sk_global_lock_open` ne l'utilise que de manière transitoire.
- **`unsafe_new_const_mode` ne met pas à jour `(*pconsts)[i]`** (`gemini` #3, `claude` H7/#6) : faux positif — sur `SKIP64`, `sk_new_const_slot` (`consts.c:55-58`) retourne déjà `cst` sans modifier `(*pconsts)[pconsts_count]` lorsque `unsafe_new_const_mode` est actif ; le `continue;` de `sk_rebind_consts_for_persistent_heap` reproduit ce comportement en conservant le slot sur `mconsts[i]` dans le tas bootstrap RO.
- **Symbole `SKIP_disable_runtime_cli_args` manquant dans `macos_persistent_heap.c`** (`gemini` #4) : faux positif — ce test est compilé avec section GC (`-ffunction-sections -fdata-sections`) et n'appelle jamais `SKIP_memory_init`.
- **Slot unique pour les constantes tuple dans `reactive/Emit.sk`** (`claude` C3) : faux positif — `Emit.sk:4311` émet un global distinct `constGlobal(name, i)` par composante scalarisée `i`.
- **`pconsts` pointant dans l'ancien `ginfo` `PROT_READ`** (`claude` H2) : faux positif — `sk_create_mapping` (`palloc.c:1213`) et `sk_load_mapping` (`palloc.c:1338`) réassignent tous deux `pconsts = &mapping->pconsts`.
- **Régression `SKIP_LIBRARY` ignorant `argv` de l'hôte** (`claude` M3/#5, `mistral` #12) : faux positif — `lib_init()` (`runtime64_specific.cpp:654-660`) fabriquait déjà un `argv` synthétique `{"library", NULL}` ; passer `(0, NULL)` ne perd aucun argument hôte et empêche `sk_disable_aslr` de relancer le processus hôte sur macOS.
- **Objets mutables dans le tas bootstrap `PROT_READ`** (`mistral` #3) : faux positif — le tas `palloc`/`binfo` ne stocke que des objets internés `DeepFrozen`/immutables et des chaînes ; les objets mutables résident dans l'obstack ou le Local GC (`gc_heap.c`).
- **`sk_palloc(0)` retournant `NULL`** (`mistral` #13) : faux positif — `sk_slot_of_size(0)` alloue dans la première classe de taille non nulle.
- **`pconsts_count` non incrémenté en mode `is_create` / races sur `SKIP_register_const_slot`** (`claude` H3, `mistral` #4) : `SKIP_initializeSkip` exécute tous les initialiseurs de constantes en mono-thread avant `skip_main`, et `sk_persist_consts` sur `upstream/main` laisse déjà `pconsts_count` à `0` en création.

---

## Points par modèle (Passe 1)

- **`vertex_ai/gemini-4-neon`** :
  - Validés : état partiel + exception `ERROR_CHANGING_CONST` (**#2**), fuite VA ~128 GiB (**#3**), borne `pconsts` count (**#4**), UB comparaison pointeurs `sk_is_bootstrap_heap` (**#5**), re-exec macOS `sk_disable_aslr` (**#7**), `__attribute__((weak))` sur `SKIP_disable_runtime_cli_args` (**#8**).
  - Écartés : UAF `ginfo->fileName`, `unsafe_new_const_mode`, lien `macos_persistent_heap.c`.
- **`azure_ai/claude-opus-5-5`** :
  - Validés : fragilité `AsmOutput.sk` menant à la découverte du code mort `ObstackStore` (**#1**), état partiel `ERROR_CHANGING_CONST` (**#2**), chevauchement `MAP_FIXED` + fuite VA (**#3**), absence de verrou / précondition mono-thread (**#6**), re-exec macOS + contrainte `@no_alloc` (**#7**), `__attribute__((weak))` + `capacity` en reload / `--capacity` (**#8**).
  - Écartés : UAF `ginfo->fileName`, slot unique `Emit.sk`, `pconsts` dans ancien `ginfo`, `pconsts_count` en `is_create`, `unsafe_new_const_mode`, régression `SKIP_LIBRARY`.
- **`mistral/mistral-large-4`** :
  - Validés : borne `pconsts` count au reload (**#4**), verrou global au reload + synchronisation threads (**#6**), re-exec macOS `sk_disable_aslr` (**#7**).
  - Écartés : objets mutables dans bootstrap `PROT_READ`, races sur `SKIP_register_const_slot`, régression `SKIP_LIBRARY`, `sk_palloc(0) == NULL`.
