# Revue : `feat/skapi-skdate` (`958fb934a` — passe 1)

- **Branche** : `feat/skapi-skdate` (`skapi = 0.5.0`, basée sur `upstream/main` `9a0528cf9`)
- **Commit analysé** : `958fb934a`
- **Modèles sollicités** : `azure_ai/claude-opus-5-5`, `azure_ai/gpt-6-astra`, `vertex_ai/gemini-4-neon`
- **Verdict** : **Modifications requises (`reviewed`) — 4 points validés (2 `[HAUT]`, 2 `[MOYEN]`)**

---

## Points validés (passe 1 — à corriger)

### 1. [HAUT] `Skapi.sk:694-726` : désaccord entre la validation RFC 3339 et `SKDate.parseFullDate`/`Calendar::parse` (perte de `t` minuscule, fractions != 3 chiffres, et rollover silencieux sur dates invalides)
- **Fichiers** : `skiplang/skapi/src/Skapi.sk:694-726` (vérifié dans `skiplang/skdate/src/parser.sk:89-214`)
- **Problèmes vérifiés directement dans `skiplang/skdate/src/parser.sk`** :
  1. **`'t'` minuscule (`parser.sk:117`)** : `parseDate` n'accepte que `' '` ou `'T'` majuscule. `"2026-12-18t14:30:00z"` passe `format: "date-time"` (`Validation.sk:910`), mais `normalizeIsoForSkDate` ne convertit pas `'t'` → `'T'`, donc `maybeGetCalendar` et `maybeGetDate` retournent **`None()`** !
  2. **Secondes fractionnaires != 3 chiffres (`parser.sk:186-204`)** : `parseTime` lit **exactement 3 chiffres** après `'.'`. Ainsi :
     - `"2026-12-18T14:30:00.5Z"` (1 chiffre, valide RFC 3339) retourne **`None()`** ;
     - `"2026-12-18T14:30:00.123456+02:00"` (6 chiffres microsecondes, ex. Go/Rust/Python) lit `'4'` à la place du signe, **perd silencieusement le fuseau `+02:00`** (`sign = None()`) et retombe sur `tz` !
  3. **Rollover silencieux sur `Params` non validés (`parser.sk:103, 113, 115, 135`)** : `parseDate` ne rejette pas `month == 0`/`day == 0` et appelle `Date::create(year, month, day)` qui fait un rollover (`"2026-02-29"` → `Some(2026-03-01)` au lieu de `None()` !).
  4. **Réécriture aveugle de `Z`/`z` + chaîne heure-seule (`Skapi.sk:695-698`)** : `normalizeIsoForSkDate` réécrit tout suffixe `Z`/`z` (y compris `"fooZ"` → `"foo+00:00"`, `"2026-12-18Z"` → `"2026-12-18+00:00"`), et une chaîne heure-seule (`"14:30:00"`) passée à `maybeGetCalendar` invoque `Time.toCalendar` → `Calendar::current()` (date courante !).
- **Correctif proposé** :
  - Valider strictement la forme ISO/RFC 3339 (`date` ou `date-time`, dont date grégorienne stricte sans rollover) avant de déléguer à `SKDate`, normaliser `s[10] == 't'` → `'T'`, normaliser la fraction décimale à 3 chiffres (padding/troncature avant le fuseau), et ne réécrire `'Z'`/`'z'` en `"+00:00"` qu'en position de suffixe fuseau (encadré d'un `try ... catch { | _ -> None() }`).
  - Documenter (et tester) la sémantique de `tz` sur `maybeGetCalendar` (`Calendar::parse` convertit dans `tz` via `deriveTimeZone`) vs `maybeGetDate` (date dans le fuseau de la chaîne ou UTC).

### 2. [HAUT] `Validation.sk:904, 766` : `format: "time"` accepte les heures sans fuseau horaire et la seconde intercalaire `:60` est acceptée à toute heure (violation RFC 3339 / JSON Schema 2020-12)
- **Fichiers** : `skiplang/skapi/src/Validation.sk:766, 904`, `skiplang/skapi/tests/ValidationTests.sk:543`
- **Problèmes vérifiés** (relevés par les 3 modèles) :
  1. JSON Schema 2020-12 §7.3.1 définit `format: "time"` comme RFC 3339 **`full-time`** (`partial-time time-offset`), où l'offset (`Z`/`z` ou `[+-]HH:MM`) est **obligatoire**. `matchesTimeSuffix(s.chars(), 0, false)` accepte `"14:30:00"` (qui échoue à la suite officielle JSON-Schema-Test-Suite). Passer `requireTz = true` (et retirer le paramètre devenu constant) et mettre à jour `ValidationTests.sk:543` (`"14:30:00"` rejeté, `"14:30:00Z"` / `"14:30:00+02:00"` / `"00:00:00-00:00"` acceptés).
  2. `sec > 60` (`766`) accepte `:60` à n'importe quelle heure (`"12:34:60Z"`, `"23:59:60+01:00"`). En RFC 3339, `sec == 60` n'est valide que lorsque l'heure ajustée en UTC vaut `23:59` (`((hour * 60 + minute - offsetSign * (offH * 60 + offM)) % 1440 + 1440) % 1440 == 23 * 60 + 59`).

### 3. [MOYEN] `Validation.sk:705-711` (`isStrictGregorianDate`) : vérifier `year = 0` (`"0000-01-01"`, `"0000-02-29"`) et les règles séculaires (`1900`/`2000`)
- **Fichier** : `skiplang/skapi/src/Validation.sk:705-711`
- **Problème vérifié** :
  - `SKDate.Date::create(year, month, day)` remplace le calcul pur `daysInMonth` par une allocation + `addMonths` + `addDays` (en supposant qu'il gère l'an `0000` bissextile du grégorien proleptique RFC 3339 sans erreur ni bascule julienne pré-1582). Ajouter des tests explicites pour `"0000-01-01"`, `"0000-02-29"`, `"1900-02-29"` (invalide), `"2000-02-29"` (valide), `"9999-12-31"` — ou conserver `daysInMonth` pur dans `Validation.sk` pour le chemin chaud.

### 4. [MOYEN] `ValidationTests.sk:528-566` : couverture de tests insuffisante sur les cas limites RFC 3339 et les helpers `Params`
- **Fichier** : `skiplang/skapi/tests/ValidationTests.sk:528-566`
- **Problème vérifié** :
  - Seul le cas nominal UTC à secondes entières (`"2026-12-18T14:30:00Z"`) est testé. Ajouter des tests couvrant :
    - `maybeGetCalendar` / `maybeGetDate` avec fractions à 1, 3 et 6 chiffres (`.5Z`, `.123Z`, `.123456+02:00`), `'t'`/`'z'` minuscules, offsets `+02:00`/`-05:00` traversant minuit, date invalide (`"2026-02-29"` → `None()`, pas de rollover !), `"fooZ"`, `"14:30:00Z"`, clé absente / valeur non-chaîne ;
    - `format: "time"` rejetant `"14:30:00"` sans fuseau et validant les secondes intercalaires (`"23:59:60Z"` / `"00:59:60+01:00"` valides, `"12:00:60Z"` / `"23:59:60+01:00"` invalides).

---

## Synthèse par modèle (passe 1)

- **`azure_ai/claude-opus-5-5`** : violation RFC 3339 / JSON Schema 2020-12 sur `format: "time"` sans offset (`[HAUT]`), désaccord validateur vs `SKDate` sur `'t'` minuscule / fractions / `:60` (`[HAUT]`, confirmés dans `parser.sk:117, 186-204`), risque sur `year = 0`, sémantique `tz`/offset de `maybeGetDate`, seconde intercalaire `:60`, et lacunes de tests.
- **`azure_ai/gpt-6-astra`** : confirmation indépendante de `format: "time"` sans offset et des secondes intercalaires `:60` impossibles, plus vérifications `Date::create(0, ...)` et `normalizeIsoForSkDate` (confirmées dans `parser.sk`).
- **`vertex_ai/gemini-4-neon`** : confirmation indépendante des bugs `normalizeIsoForSkDate` (`.123Z`/microsecondes, `'t'` minuscule, suffixe `Z` aveugle), rollover silencieux de `maybeGetDate("2026-02-29")`, `format: "time"` sans offset, seconde intercalaire `:60`, et couverture de tests.

---

# Passe 2 (`8c8682f70`)

- **Commit de correction analysé** : `8c8682f70`
- **Modèles sollicités** : `azure_ai/claude-opus-5-5`, `azure_ai/gpt-6-astra`, `vertex_ai/gemini-4-neon` (HTTP 200 sur les 3 modèles)
- **Verdict** : **Modifications requises (`reviewed`) — 2 `[MOYEN]`, 1 `[BAS]`**

## Suivi des points de la passe 1

| # | Point passe 1 | État passe 2 (vérifié dans le code) |
|---|---|---|
| 1 | Désaccord validateur RFC 3339 vs `SKDate` | **Presque corrigé** (`t`/`z`, fractions 1/3/6 chiffres, dates invalides rejetées, suffixe `Z`/`z` strict, heure-seule rejetée). **Reste la seconde intercalaire `:60`** (point #1 ci-dessous). |
| 2 | `format: "time"` sans offset & `:60` | **Corrigé sur `time`** (offset obligatoire et `utcMinutes == 23*60+59`) ; **reste la date de fin de mois sur `date-time` avec `:60`** (point #2 ci-dessous). |
| 3 | Grégorien proleptique (`0000`, `1900`, `2000`, `9999`) | **Corrigé** (`daysInGregorianMonth` pur + tests aux bornes). |
| 4 | Couverture de tests | **Très améliorée** ; il manque les tests `Params` pour `:60`, `maybeGetCalendar("day")` et `-00:00` (point #3 ci-dessous). |

## Points validés (passe 2 — à corriger)

### 1. [MOYEN] `Validation.sk:828-863`, `Skapi.sk:703-730` : la seconde intercalaire `:60` passe la validation `date-time` mais échoue silencieusement dans `SKDate` (`parser.sk:175`)
- **Fichiers** : `skiplang/skapi/src/Validation.sk:845`, `skiplang/skapi/src/Skapi.sk:703-730` (vérifié dans `skiplang/skdate/src/parser.sk:175`)
- **Problème vérifié** (relevé indépendamment par Opus, GPT et Gemini) :
  - `skiplang/skdate/src/parser.sk:175` rejette explicitement `seconds >= 60` (`if (seconds >= 60) return None();`).
  - `normalizeRfc3339ForSkDate` recopie `:60` tel quel (`Range(11, 19)`), donc une chaîne `date-time` valide selon `format: "date-time"` (ex. `"2016-12-31T23:59:60Z"` ou `"2017-01-01T00:59:60+01:00"`) renvoie **`None()`** dans `maybeGetCalendar` et `maybeGetDate` (désaccord validateur/parseur).
- **Correctif proposé** :
  - Dans `normalizeRfc3339ForSkDate`, lorsque `cs[17] == '6' && cs[18] == '0'`, borner explicitement `:60` (et toute fraction éventuelle) à `:59.999` (pratique standard sans rollover sur le jour suivant, en documentant ce clamping) et ajouter des tests `maybeGetCalendar` / `maybeGetDate` pour `"2016-12-31T23:59:60Z"` et `"2017-01-01T00:59:60+01:00"` (vérifiant que la date civile est préservée sans bascule au lendemain).

### 2. [MOYEN] `Validation.sk:815-819, 977-984` & `ValidationTests.sk:549` : `format: "date-time"` accepte `:60` sur un jour quelconque du mois (`"2026-12-18T23:59:60Z"`)
- **Fichiers** : `skiplang/skapi/src/Validation.sk:815-819, 977-984`, `skiplang/skapi/tests/ValidationTests.sk:548-550`
- **Problème vérifié** (relevé par GPT) :
  - En RFC 3339 §5.7, une seconde intercalaire positive n'est admise qu'au dernier jour d'un mois en UTC (pas un 18 décembre). Actuellement `ValidationTests.sk:549` asserte même que `"2026-12-18T23:59:60Z"` est valide.
- **Correctif proposé** :
  - Pour `date-time` avec `sec == 60`, vérifier aussi que la date ajustée en UTC (après report d'offset `-1`/`0`/`+1` jour) est le dernier jour du mois (`utcDay == daysInGregorianMonth(utcYear, utcMonth)`). Remplacer le test positif par `"2016-12-31T23:59:60Z"` (+ `"2017-01-01T00:59:60+01:00"`) et ajouter un test rejetant `"2026-12-18T23:59:60Z"`. Garder `format: "time"` indépendant de la date.

### 3. [BAS] Visibilité publique de `normalizeRfc3339ForSkDate` (`Validation.sk:828`) et tests `Params` manquants (`ValidationTests.sk`)
- **Fichiers** : `skiplang/skapi/src/Validation.sk:828`, `skiplang/skapi/tests/ValidationTests.sk:594-647`
- **Points vérifiés** :
  1. `normalizeRfc3339ForSkDate` est exposée en `fun` publique dans `module Skapi;` (alors que tous les autres helpers de `Validation.sk` sont `private fun`) ; la garder interne (`private` dans le module si accessible depuis `Skapi.sk`, ou interne à `Params`).
  2. Vérifié dans `skiplang/skdate/src/date.sk:55-57, 564-566` et `parser.sk:233-250` : `Calendar::parse("2024-02-29", tz)` fonctionne (`00:00:00` dans `tz`) et `"-00:00"` fonctionne (`toSeconds() == 0`), mais aucun test ne les couvre — ajouter des assertions pour `params.maybeGetCalendar("day")` (date 10 caractères) et `"2026-12-18T14:30:00-00:00"` dans `ValidationTests.sk`.

## Synthèse par modèle (passe 2)

- **`azure_ai/claude-opus-5-5`** : désaccord `:60` entre validateur et `SKDate` (`[MOYEN]`, confirmé à `parser.sk:175`), couverture `maybeGetCalendar("day")` / `-00:00`, visibilité publique de `normalizeRfc3339ForSkDate`.
- **`azure_ai/gpt-6-astra`** : **date invalide pour `:60` en `date-time` (`"2026-12-18T23:59:60Z"`, `[MOYEN]`)**, gestion `:60` non testée dans `Params`, `maybeGetCalendar("day")` non testé.
- **`vertex_ai/gemini-4-neon`** : confirmation indépendante du rejet/désaccord `:60` dans `SKDate` (`[MOYEN]`), couverture `maybeGetCalendar("day")` et `-00:00`, visibilité publique de `normalizeRfc3339ForSkDate`.

---

# Passe 3 (`cc1b6f2f0`)

- **Commit de correction analysé** : `cc1b6f2f0`
- **Modèles sollicités** : `azure_ai/claude-opus-5-5`, `azure_ai/gpt-6-astra`, `vertex_ai/gemini-4-neon` (HTTP 200 sur les 3 modèles)
- **Verdict** : **Approuvé à l'unanimité (`to-clean`) — aucun point bloquant.**

## Vérification des points de la passe 2

1. **Clamping `:60` -> `:59.999` (`Validation.sk:888-908`, `Skapi.sk:696-699`)** : **Corrigé** — `isLeapSec` consomme d'éventuelles fractions (`.500`, etc.) et émet `59.999` en conservant le fuseau ; documenté et testé sur `"2016-12-31T23:59:60Z"` et `"2017-01-01T00:59:60+01:00"` (`maybeGetCalendar` -> UTC `2016-12-31 23:59:59.999`, `maybeGetDate` -> `2016-12-31` / `2017-01-01` sans rollover).
2. **Fin de mois UTC pour `:60` en `date-time` (`Validation.sk:765-791, 849-858, 1029-1047`)** : **Corrigé** — `isUtcMonthEnd` contrôle la date ajustée en UTC après report `dayDelta`, rejette `"2026-12-18T23:59:60Z"` (et `"2016-12-30T22:59:60-01:00"`), accepte les fins de mois UTC (`2016-12-31`, `2017-01-01+01:00`, `2016-02-29`, `2015-02-28`, `0000-01-01+01:00`) ; `format: "time"` reste indépendant de la date.
3. **Visibilité & tests (`Validation.sk:868`, `ValidationTests.sk:583-678`)** : **Corrigé** — `normalizeRfc3339ForSkDate` passé en `private fun` ; tests ajoutés pour `maybeGetCalendar("day")` (date 10 caractères) et `"-00:00"`.

## Synthèse par modèle (passe 3)

- **`azure_ai/claude-opus-5-5`** : Approuvé (tous les points passe 2 corrigés, aucun point bloquant).
- **`azure_ai/gpt-6-astra`** : Approuvé (arithmétique de report UTC et clamping validés, aucun finding résiduel).
- **`vertex_ai/gemini-4-neon`** : Approuvé (les 3 constats passe 2 proprement corrigés, prêt pour nettoyage/PR).
