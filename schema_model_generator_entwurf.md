# Schema → Model Generator — Entwurf (zum Gegenlesen)

Stand: 2026-12-11. Baut auf der json-Lese-Value (#152, spec/76) auf. `from_json`/`to_json`
entfallen — Laufzeit-(De)Serialisierung der erzeugten Models läuft über das vorhandene
`sys.serialize` / `sys.deserialize` (spec/29 §5, inkl. `bare` JsonStyle für fremdlesbares JSON).

## 1. Ziel

JSON-Schemas in `exodus.json` hinterlegen; ein eingebauter, generischer aiml-Hook wandelt sie
**vor dem Compile** in aiml-Model-`.aiml` um, die die Main ganz normal `import`-iert. Ein Build,
kein Re-Glob (der Import-Closure zieht die erzeugten Dateien, nicht eine `sources`-Liste).

## 2. Konfiguration — `schemed_model`

Allein die Präsenz von `schemed_model` aktiviert den Generator; **kein** manuelles
`pre_compilation` nötig.

```json
{
  "$schema": "exodus.project.config-1.0",
  "name": "app",
  "sources": ["main.aiml"],
  "schemed_model": [
    "schemas/user.schema.json",
    { "file": "schemas/order.json", "out": "generated/order.aiml", "type": "Order" }
  ]
}
```

Eintrag = Pfad (String) oder Objekt mit Overrides `file` / `out` / `type`.
Optionaler globaler Schlüssel `schemed_model_out_dir` (Default `generated/`).

## 3. Build-Integration (build.cpp)

- Beim Parsen von `exodus.json`: wenn `schemed_model` vorhanden, wird der eingebaute Generator
  als **impliziter `pre_compilation`-Hook** eingereiht.
- Reihenfolge: Generator **zuerst**, danach ein ggf. vom User gesetzter `pre_compilation`-Hook
  (der User-Hook sieht die erzeugten Dateien bereits).
- Der Generator ist eine **mitgelieferte** `.aiml` (z. B. `lib/schemagen/main.aiml` im Repo bzw.
  im venv installiert), ausgeführt wie jeder Hook: `<compiler> <schemagen.aiml>` (JIT), mit den
  Standard-Hook-Env-Variablen — entscheidend `AIML_BUILD_CONFIG` (= Pfad zu `exodus.json`).
- Exit-Code ≠ 0 bricht den Build ab und nennt „schema generation" als Stage (wie F68-87).
- F68-87 bleibt gewahrt: der Hook ändert **nicht** die Config, er schreibt nur Dateien, die der
  Import-Graph der Main dann aufgreift.

## 4. Standalone-CLI

Zum Regenerieren ohne Full-Build und zum Testen beliebiger Hooks:

```
aiml build --hook pre_compilation -c exodus.json     # einen Stage-Hook standalone
aiml build --gen               -c exodus.json         # nur die Schema-Generierung
```

(Unterbefehl in `build.cpp`: parst die Config, setzt dieselben Env-Variablen, ruft den/die
Hook(s) — oder gezielt den Generator — und beendet sich mit dessen Exit-Code. Kein Compile/Link.)

## 5. Generator-Ablauf (die mitgelieferte `schemagen.aiml`)

1. `AIML_BUILD_CONFIG` lesen → `exodus.json` mit `json.parse` (#152) öffnen.
2. `schemed_model`-Liste durchlaufen; pro Eintrag `file`/`out`/`type` auflösen.
3. Schema-Datei mit `json.parse_file` parsen; `$ref`/`$defs` auflösen (dokument-intern und über
   Dateigrenzen — siehe §6).
4. Typen mappen (§6) → **eine Datei pro Typ** unter `generated/<stem>/<TypeName>.aiml`.
5. **Barrel** `generated/<stem>.aiml` schreiben, das alle Teiltypen per `import` einbindet.
   Stabiler Import für die Main: immer `import: "generated/<stem>.aiml"`, egal wie viele Typen.
   (Bei einem einzigen kleinen Typ darf der Barrel entfallen und die Datei selbst `generated/<stem>.aiml` sein — Importpfad bleibt gleich.)
6. Idempotenz: nur schreiben, wenn sich der Inhalt ändert (Mtime/Diff), damit unveränderte
   Schemas keinen Rebuild auslösen.

## 6. JSON-Schema → aiml-Typ-Mapping (vollständig, gestaffelt umgesetzt)

| JSON Schema | aiml |
|---|---|
| `type: object` + `properties` | `class`/Model; ein Feld pro Property |
| `type: string` | `string` |
| `type: integer` | `i64` (oder `i32` bei `format: int32`) |
| `type: number` | `f64` (`f32` bei `format: float`) |
| `type: boolean` | `bool` |
| `enum` (String/Zahl) | aiml-`enum` (Werte-Namen sanitisiert; String-Enums brauchen eine Namenstabelle) |
| `type: array`, `items: T` | `list<T>` |
| `additionalProperties: T` | `map<string:T>` (frei benannte Schlüssel) |
| `$ref` / `$defs` | je referenzierte Definition ein **eigener** Typ (= eigene Datei); Ref → Feldtyp `ptr<RefTyp>` bzw. Inline-Typ |
| `allOf` | Properties der Teile zu **einem** Model gemerged (Intersection) |
| `oneOf` / `anyOf` | **offene Entscheidung, siehe unten** |
| `required` | rein informativ (aiml-Felder haben immer Defaults); optional/`nullable` → `ptr<T>` wenn „fehlend" ausdrückbar sein muss |
| `format` (date-time, uuid, …) | Basistyp `string` + Alias/Kommentar; keine eigene Validierung in Slice 1 |

**Offene Entscheidung `oneOf`/`anyOf`:** aiml hat keinen Summen-/Union-Typ. Zwei Wege:
- **(a) Diskriminiertes Struct** *(Empfehlung)*: ein Model mit einem `kind`-Enum-Diskriminator +
  je Variante ein optionales Feld. Einfach, mappt direkt aus JSON, gut mit `sys.serialize`.
- **(b) Interface + Variantenklassen** (spec/36/58): je Variante eine Klasse, gemeinsames
  Interface, polymorpher Feldtyp `ptr<Iface>`. Treuer zum Schema, aber deutlich schwerer und
  verlangt eine gemeinsame Dispatch-Fläche.

**Namens-Sanitisierung:** Typ aus `title` → PascalCase, sonst aus `<stem>`. aimls 3-Zeichen-Regel
(spec/49 §23) erzwingt ≥3 Zeichen — zu kurze Namen werden gepolstert/abgelehnt. Property-Namen,
die aimls Regeln brechen (zu kurz, Sonderzeichen), bekommen einen `alias` (spec/15), sodass
`sys.deserialize` das fremde JSON trotzdem per Original-Schlüssel liest.

## 7. Tests & Valgrind

- Funktionstest: kleines Schema → generierte Models kompilieren & round-trippen (`sys.serialize`
  → `sys.deserialize`), inkl. verschachteltes Objekt, `array`, `additionalProperties`, `$ref`,
  `allOf`, `oneOf`.
- Split-Test: ein Schema, das >1000 Zeilen erzeugt → mehrere Typdateien + Barrel; alles
  kompiliert über den stabilen Import.
- **Leak-Gate**: der Generator selbst nutzt die json-Value → eine Probe, die viele Schemas parst
  und navigiert, 0 Leaks (in die GREEN-Liste).
- CLI-Test: `aiml build --gen -c …` erzeugt dieselben Dateien wie der Build-Hook.

## 8. Offene Punkte für dich

1. `oneOf`/`anyOf` → **(a)** diskriminiertes Struct oder **(b)** Interface+Varianten?
2. Ort der mitgelieferten `schemagen.aiml` im Repo (`lib/schemagen/`?) und Install-Pfad im venv.
3. CLI-Form: `aiml build --gen` / `--hook <stage>` (mein Vorschlag) oder lieber ein eigener
   Unterbefehl `aiml gen`?
