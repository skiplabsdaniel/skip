# Revue : `feat/skbind-js` (implémentation Skip natif `skiplang/skbind` + `skiplang/skbind-js`)

- **Commit revu** : `61722aa0e` (`feat(skiplang): add reactive SKStore FFI binding packages skbind and skbind-js`)
- **Base** : `49b8ad704` (0 chevauchement avec `upstream/main` `c228ad127`)
- **Refines** : aucun
- **Modèles consultés** : `vertex_ai/gemini-4-neon`, `azure_ai/claude-opus-5-5`, `azure_ai/gpt-6-astra`
- **Verdict** : **À corriger (`reviewed`)** — 7 `[BLOQUANT]`, 6 `[MAJEUR]`, 4 `[MINEUR]`

## Points validés

### `[BLOQUANT]`

1. **Incompatibilité de compilation C++ entre `skiplang/skbind-js/src/Graph.sk` et `skipruntime-ts/addon/src/common.h`**
   - **Emplacements** : `Graph.sk:225,247,372,377,403` (comparé à `skipruntime-ts/addon/src/common.h:37,40`).
   - **Constat vérifié** :
     - `skbinding::NatTryCatch` (`common.h:37`) attend `std::function<void(Napi::Env)>`, alors que `Graph.sk:372,377` émet `[&]() { ... }` (sans paramètre `Napi::Env`) -> ne compile pas.
     - `skbinding::ToSKString` (`common.h:40`) prend `Napi::Value`, alors que `Graph.sk:225` lui passe `${infoExpr}.As<Napi::String>().Utf8Value()` (`std::string`) -> ne compile pas.
     - `skbinding::FromSKString` (`Graph.sk:247`) et `skbinding::SKStringToStdString` (`Graph.sk:403`) n'existent ni dans `common.h` ni dans `common.cc`.
     - Les tests dans `SkbindJsTests.sk` ne vérifient que des sous-chaînes sans compiler le C++ généré.
   - **Correctif proposé** : Aligner `Graph.sk` sur les vraies signatures de `skipruntime-ts/addon/src/common.h` (ou ajouter les helpers manquants dans `common.h`/`common.cc`) et vérifier la compilation C++ (`clang++ -fsyntax-only` contre `common.h`) dans un test.

2. **Réactivité SKStore cassée dans `collectSortedValues` (`Graph.sk:457-470, 638-720`)**
   - **Constat vérifié** : `tsFileDir`, `wasmFileDir`, `napiToJsFileDir` et `napiFromJsFileDir` mappent uniquement `abiDirs.meta` et appellent `collectSortedValues(ctx, handle)` qui exécute `dir = context.getEagerDir(handle.dirName); for (rawKey in dir.keys()) { handle.getArray(ctx, ...); }`. Or `dir.keys()` ne prend pas `context` et n'enregistre **aucune dépendance réactive sur l'ensemble des clés** (`Path::dirTag`). Si une nouvelle fonction (export/import) ou un nouveau type est ajouté à `abiDirs` sans modifier `abiDirs.meta`, les fichiers générés ne sont **pas invalidés** et restent périmés. De plus, tous les `meta` écrivent sur le même `SID` fixe sans garantir un singleton.
   - **Correctif proposé** : Utiliser une agrégation réactive suivie par `SKStore` (`EHandle::multiMap` ou réduction des fragments sur une clé sentinelle / `getIter(ctx)` enregistrant `dirTag`), et ajouter un test dans `SkbindJsTests.sk` vérifiant l'invalidation lors de l'**ajout** et de la **suppression** d'une clé dans `exports`, `imports` et `types`.

3. **`Option<T>` Wasm ABI cassé par la sentinelle `0`, lookup par nom sanitisé et shadowing de paramètres (`Graph.sk:88-187`)**
   - **Constat** :
     - `Option<T>` utilise `0` comme sentinelle `null`, ce qui corrompt `Option<Bool>` (`false` -> `null`), `Option<Int32>`/`Option<Float>` (`0` -> `null`), `Option<Option<T>>` (`Some(None)` -> `None`), et `Option<Int>` (`wasmRawType` renvoie `"number"`, `marshalJsToWasm` mélange `0` et `bigint`, `expr === 0` est toujours faux pour `0n`, le tout masqué par le cast `as never`).
     - Les appels d'export (`raw.${sym}`) et les clés d'import utilisent `Skbind.sanitizeIdent(f.symbol)` au lieu du symbole Wasm brut `f.symbol`, cassant la liaison dès que `f.symbol` diffère de sa version sanitisée.
     - Les paramètres nommés `raw`, `helpers`, `toBinding`, `rawRes` ou `res` masquent les variables internes du wrapper ou provoquent `SyntaxError` / `ReferenceError` (TDZ).
   - **Correctif proposé** : Restreindre la sentinelle `0` aux types pointeur/chaîne (`String`, `OpaqueHandle`) et rejeter ou encoder correctement les `Option<scalar>`/`Option<Option<...>>` ; retirer `as never` ; indexer `raw` et l'objet d'imports par `f.symbol` échappé (`raw["..."]`) ; préfixer/désambiguïser les paramètres et variables locales générées.

4. **N-API : `Option<T>` et `AbiFun` tombant en `void*`/`Napi::External<void>` + `AbiNever` invalide (`Graph.sk:191-257`)**
   - **Constat** : `mapAbiTypeToC`, `jsToCArg` et `cToJsVal` n'ont pas de branches pour `AbiApply("Option", [T])` ni `AbiFun` : ils tombent dans `_ -> void*` / `Napi::External<void>`, provoquant des crashs/UB dès que JS passe `string | null`, `bigint | null`, `number | null` ou une fonction comme annoncé par `binding.generated.ts`. Par ailleurs `AbiNever` retourne `"void"` en C mais tombe dans `_ ->` dans `cToJsVal` (`valExpr == nullptr ? ...`, C++ invalide).
   - **Correctif proposé** : Gérer explicitement `Option<T>` (et rejeter ou supporter proprement `AbiFun`) dans le marshaling C++, et traiter `AbiNever` avec `Void`.

5. **N-API `AsyncWorker` et `renderNapiToJsWrap` : `std::terminate`, pointeurs Skip cross-thread et exception pendante (`Graph.sk:260-385`)**
   - **Constat** :
     - `AsyncWorker::Execute()` appelle `${f.symbol}(...)` sur le thread-pool libuv sans `try/catch` (`std::terminate()` sur toute exception Skip/C++).
     - Les arguments `char*` (Skip string allouée sur le thread JS via `ToSKString`) et `void*` sont passés bruts au thread worker, et `result_` (`char*`/`void*`) produit dans le worker est lu dans `OnOK()` sur le thread JS (dangling pointers / courses non thread-safe sur l'obstack/GC Skip).
     - En mode sync, après `skbinding::NatTryCatch(...)`, `return cToJsVal("res", ...)` s'exécute même si une exception JS est pendante (`res == nullptr`).
   - **Correctif proposé** : Garder `if (env.IsExceptionPending()) return env.Undefined();` après `NatTryCatch`. Dans `AsyncWorker`, copier les chaînes en `std::string` côté JS, encadrer `Execute()` dans `try/catch` -> `SetError(...)` avec un modèle thread-safe/sérialisé pour le runtime Skip, recopier les chaînes retournées en `std::string` avant `OnOK()`, et rejeter ou épingler les handles bruts en mode `async_worker`.

6. **N-API `generateNapiFromJs` : TSFN null/fuite/teardown, `callback_async` non-`void`, `Option<String>` et retour `Int` 64 bits (`Graph.sk:390-455, 570-635`)**
   - **Constat** :
     - Si une callback manque dans `callbacks` ou avant init, `kTsfn_<sym>` est null (UB sur `NonBlockingCall` + fuite `data`). Le statut de `NonBlockingCall` est ignoré (`napi_closing` / `napi_queue_full` fuit `data`). La lambda TSFN ne teste pas `env == nullptr || jsFn == nullptr` au teardown et saute `delete p` si `jsFn.Call` lève.
     - Une callback `callback_async` à retour non-`void` tombe silencieusement dans la branche `else` synchrone (accès V8 depuis un thread natif -> crash).
     - `Option<String>` passe `nullptr` à `SKStringToStdString` (UB).
     - Les retours `Int` (`int64_t`) passent par `CallJSNumberFunction` (`double` -> perte de précision > 2^53 et rupture avec `bigint` attendu en TS/Wasm, verrouillé dans `SkbindJsTests.sk:136`).
     - Les fonctions `extern "C"` ne bloquent pas les exceptions C++ (`new Payload`, `Napi::*`) avant la frontière `extern "C"`.
   - **Correctif proposé** : Vérifier `!kTsfn_<sym>` et `NonBlockingCall(...) != napi_ok` (`delete data`), utiliser `std::unique_ptr<Payload>` et `if (env != nullptr && jsFn != nullptr)` dans la lambda TSFN ; rejeter `callback_async` non-`void` ; gérer `std::optional<std::string>` pour `Option<String>` ; encadrer les `extern "C"` dans `try/catch` ; utiliser un helper BigInt (`CallJSBigInt64Function`) pour les retours `Int`.

7. **Sécurité de `writeGeneratedFiles` (`Abi.sk:315-344`) et validation de schéma / injection (`Abi.sk:121-309`, `Graph.sk`)**
   - **Constat** :
     - `writeGeneratedFiles` fait `Path.join(outDir, name)` sans valider `name` (un `name` contenant `..` ou un chemin absolu sort d'`outDir` ; un `dest` répertoire casse `readTextFile`/`mv`), utilise `tmp = "${dest}.tmp.${Time.time_ns()}"` (collisions concurrentes et fuite de `.tmp` si `mv` échoue).
     - `parseAbiJson` accède aux champs via `o["..."]` (lève `KeyNotFound` au lieu d'`AbiParseError`), ne valide ni `symbol` (autorisant l'injection de code C++/TS dans `renderNapiDecl`, `"${f.symbol}"` et les commentaires `// Source target: ${meta.target}`), ni `direction`, `execution_mode`, `AbiTypeDef.kind`, ni l'unicité des `symbol` (doublons silencieusement écrasés dans `writeKeyedDir`).
     - `sanitizeIdent` renvoie `""` sur chaîne vide, collisionne (`a.b` == `a_b`) et n'échappe pas les mots-clés réservés JS/TS/C++ (`class`, `delete`, `default`, `new`, `int`, etc.).
   - **Correctif proposé** : Valider `name` dans `writeGeneratedFiles` (non vide, sans `/` ni `..`), ajouter un nonce unique au fichier temporaire et le nettoyer en cas d'erreur ; valider tous les champs/enums/symboles (`^[A-Za-z_][A-Za-z0-9_]*$`) et l'unicité dans `parseAbiJson` ; échapper tous les littéraux chaîne et commentaires ; gérer mots-clés réservés et collisions d'identifiants.

### `[MAJEUR]`

1. **État statique global N-API non context-aware (`Graph.sk:570-635, 750-820`, `SkbindJsTests.sk:132`)** : `static Napi::ObjectReference kGeneratedToBinding` et `static Napi::ThreadSafeFunction kTsfn_*` fuitent sur ré-initialisation, ne sont jamais libérés via `env.AddCleanupHook` (UAF au teardown avec `Unref`), et cassent sous `worker_threads` / multi-`napi_env`. Stocker dans `env.SetInstanceData` avec cleanup hook.
2. **Validation manquante des arguments N-API et `lossless` ignoré (`Graph.sk:213-230, 360-385`)** : `.As<T>()` appelé sans `IsBigInt()`/`IsNumber()`/`IsString()`/`IsExternal()`, `bool lossless = true; (void)lossless;` tronque silencieusement les BigInt hors `[-2^63, 2^63 - 1]`, et les entiers étroits (`Int8`/`Int16`/`UInt8`/`UInt16`) sont tronqués sans contrôle de bornes.
3. **`UInt32` signé en retour Wasm (`Graph.sk:111-119`)** : ajouter `(${expr} >>> 0)` pour `UInt32` dans `marshalWasmToJs`.
4. **Shadowing de paramètres en C++ (`Graph.sk:251-257, 395-455`)** : les paramètres nommés `env`, `scope`, `cb`, `args`, `data` ou `Payload` provoquent des redéclarations ou une auto-initialisation UB (`auto* data = new Payload{data}`). Préfixer les noms de paramètres ou les variables internes.
5. **Types TS incomplets (`Graph.sk:28-85`)** : `Option<AbiFun>` manque de parenthèses (`((...) => R) | null`), `AbiTparam` n'est pas déclaré `<T>` sur la signature de méthode, les unions `base` omettent les arguments de type des enfants génériques, un champ nommé `kind` entre en collision avec `readonly kind: "..."`, et `AbiFun` dans `gen-wasm` passe une fonction JS comme `number` brut.
6. **Multivalue silencieuse dans `Abi.sk:329-330` et les mappers de `Graph.sk`** : `files[0]` / `values.first` ignore silencieusement les collisions de clés ; ajouter `invariant(files.size() == 1, ...)`.

### `[MINEUR]`

1. `skiplang/skbind-js/src/Main.sk:40-46` : encadrer `readTextFile`/`parseAbiJson`/`writeGeneratedFiles` dans `try/catch` pour afficher un message propre et quitter avec code 1.
2. `skiplang/skbind/src/Abi.sk:88-111, 274` : normaliser `prefix` (éviter les `//` si `prefix` finit par `/`) et corriger la coquille `` `AbiTypeDef(${name}).fields")` `` ligne 274.
3. `skiplang/skbind-js/src/Graph.sk:638-820` : émettre `(void)env;` / `(void)exports;` / `void helpers;` pour éviter les erreurs `-Wunused-parameter -Werror` / `noUnusedParameters` sur les ABI sans exports ou sans callbacks async.
4. `skiplang/skbind-js/tests/SkbindJsTests.sk:90, 170-223` : ajouter des tests d'ajout/suppression de clés (pour couvrir la réactivité de `collectSortedValues`), vérifier que `ts`/`wasm` changent aussi à l'étape 2, vérifier l'absence de l'ancienne signature `loud: boolean`, et couvrir les cas négatifs de validation (mots-clés, doublons, injections, enums invalides).

## Points par modèle et faux positifs écartés

- **Convergence 3/3 (`gemini-4-neon`, `claude-opus-5-5`, `gpt-6-astra`)** : réactivité `collectSortedValues` (`dir.keys()`), `Option<T>` sentinelle `0` + `UInt32` + lookup symbole sanitisé + shadowing Wasm, N-API `Option<T>`/`AbiFun` + `AsyncWorker` sans `try/catch` et pointeurs Skip cross-thread + TSFN null/teardown/fuite/`callback_async` non-`void`/retour `Int` 64 bits + état statique global non context-aware, validation `parseAbiJson`/`sanitizeIdent`/échappement/`writeGeneratedFiles`.
- **Découverte supplémentaire par vérification directe** : incompatibilité de compilation C++ entre `Graph.sk` et `skipruntime-ts/addon/src/common.h` (`NatTryCatch`, `ToSKString`, absence de `FromSKString` et `SKStringToStdString`).
- **Faux positif écarté** : *« `SkbindJs` module absent du diff »* (`gemini`, `claude`, `gpt` sur `s1`) — artefact du découpage du diff en tranches (`Graph.sk` était dans `s2a`/`s2b`/`s2c`).
