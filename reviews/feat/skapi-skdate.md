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
