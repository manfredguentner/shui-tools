# `shjt` — Minimalistisches JSON-Werkzeug für POSIX-`sh`

`shjt` ist ein kleines C99-CLI-Werkzeug (auf Basis von `cJSON`), das JSON zwischen Standard-Streams (`stdin`/`stdout`) und POSIX-Shell-Skripten (`sh`) übersetzt.  
Die Programmlogik (Schleifen, Bedingungen, Filter) bleibt bewusst im `sh`-Skript – `shjt` übernimmt ausschließlich das sichere Parsen, Extrahieren, Ändern und Escapen von JSON.

---

## Wichtige Regeln für LLMs & Skript-Autoren

1. **Keine `jq`-Pfadsyntax!** Pfade sind immer **einzelne CLI-Argumente**, getrennt durch Leerzeichen:
   - Falsch: `shjt get .choices[0].message`
   - Richtig: `shjt get choices 0 message`
2. **Array-Indizes sind 0-basiert** (`0`, `1`, `2`, ...).
3. **Nur POSIX-`sh` erforderlich:** Alle Beispiele funktionieren ohne Bash-Erweiterungen (`[[`, `<<<`, Arrays).
4. **In-Place-Dateien niemals direkt überschreiben:** `shjt set -i f.json ... > f.json` leert `f.json` vor dem Lesen. Immer über eine temporäre Datei arbeiten (`> f.tmp && mv f.tmp f.json`).
5. **Keys mit führendem `-`:** Falls ein Objekt-Key mit `-` beginnt (z. B. `-flag`), muss `--` vor dem Pfad stehen: `shjt get -- -flag`.
6. **Unterbefehl `sh` vs. `-h`:** Bei allen Befehlen außer `sh` zeigt `-h` die Hilfe. Bei `shjt sh` aktiviert `-h` das `shjt`-Pfadformat; für die Hilfe von `sh` wird `shjt sh --help` oder `shjt sh -?` verwendet.

---

## Übersicht aller Befehle

| Befehl | Zweck | Kurzform |
| :--- | :--- | :--- |
| `get` | Wert oder Block auslesen | `shjt get [-i file] [-r\|-S] [-p] [path...]` |
| `set` | Wert oder Block schreiben/ergänzen | `shjt set [-i file \| -N] (-s str \| -j json) [-p] [path...]` |
| `del` | Key oder Array-Element löschen | `shjt del [-i file] [-p] path...` |
| `len` | Länge von Array, Objekt oder String | `shjt len [-i file] [path...]` |
| `each` | Array-Elemente oder Objekt-Keys zeilenweise ausgeben | `shjt each [-i file] [-r] [path...]` |
| `str` | Einzelnen Text JSON-escapen oder unescapen | `shjt str [-i file] [-r]` |
| `sh` | Pfade & Werte flach darstellen (Entdecker-Modus) | `shjt sh [-i file] [-h] [path...]` |

---

## Pfadauflösung

- Jeder Pfad besteht aus 0 oder mehr Positions-Argumenten nach den Optionen.
- Ist der aktuelle Knoten ein **Objekt**, wird das Argument als **exakter (case-sensitiver) Key** gesucht.
- Ist der aktuelle Knoten ein **Array**, muss das Argument eine nicht-negative Ganzzahl (`0`, `1`, ...) sein.
- Ein **leerer Pfad** bezieht sich auf das Wurzel-Dokument.

---

## Befehlsreferenz

### `get` — Werte und Blöcke lesen
```sh
shjt get [-i file] [-r | -S] [-p] [path...]
```
- **Standard (ohne `-r`/`-S`):** Gibt gültiges, kompaktes JSON zurück. Strings sind in `"` eingeschlossen und JSON-escaped (`"Max\n\"Boss\""`).
- **`-r` (Raw / Unescaped):** Gibt Strings ohne äußere `"` und mit echten Steuerzeichen (z. B. Zeilenumbrüchen) aus. Zahlen, Booleans, `null`, Objekte und Arrays werden als kompaktes JSON ausgegeben.
- **`-S` (Stringify):** Serialisiert den Zielknoten (auch ganze Objekte/Arrays) als JSON-escaped String (z. B. `{"a":1}` $\rightarrow$ `"{\"a\":1}"`). Ideal für eingebettete JSON-Payloads.
- **`-p` (Pretty):** Formatiert die JSON-Ausgabe mehrzeilig mit Einrückung.
- **`-i file`:** Liest JSON aus `file` statt `stdin` (`-` = `stdin`).
- *Hinweis:* `-r` und `-S` schließen sich gegenseitig aus.

### `set` — Werte und Blöcke schreiben
```sh
shjt set [-i file | -N] (-s str | -j json) [-p] [path...]
```
- **Eingabedokument:** Standardmäßig von `stdin`, oder aus `-i file`, oder mit **`-N`** als neues leeres Objekt `{}`. (`-N` und `-i` schließen sich aus.)
- **`-s str` (Raw String):** Übernimmt `str` als Rohtext und escaped ihn automatisch als JSON-String.
- **`-j json` (JSON-Literal/Block):** Parst `json` als JSON (`42`, `true`, `null`, `"abc"`, `[1,2]`, `{"a":1}`).
- **Wert von `stdin` lesen (`-s -` oder `-j -`):** Liest beliebig große/mehrzeilige Werte von `stdin`. Erfordert zwingend `-i file` oder `-N` für das Basisdokument.
- **Auto-Create & Array-Append:**
  - Fehlende Zwischen-Objekte im Pfad werden automatisch als `{}` angelegt.
  - Bei einem vorhandenen Array hängt **`-` als letztes Pfad-Argument** den neuen Wert an das Ende des Arrays an (`shjt set -s "neu" items -`).
  - Ein vorhandener numerischer Index (`0 .. len-1`) ersetzt das Element an dieser Stelle.
  - Ein leerer Pfad ersetzt das gesamte Wurzel-Dokument.

### `del` — Einträge löschen
```sh
shjt del [-i file] [-p] path...
```
- Löscht den angegebenen Key aus einem Objekt oder das Element am angegebenen Index aus einem Array.
- Mindestens ein Pfad-Segment ist erforderlich.

### `len` — Länge bestimmen
```sh
shjt len [-i file] [path...]
```
- **Array:** Anzahl der Elemente.
- **Objekt:** Anzahl der Schlüssel.
- **String:** Länge in **Bytes** (`strlen`, bei UTF-8 nicht gleich Unicode-Zeichenzahl).
- Bei Zahlen, Booleans oder `null` bricht `len` mit Exit-Code `1` ab.

### `each` — Für `sh`-Schleifen zerlegen
```sh
shjt each [-i file] [-r] [path...]
```
- **Bei Arrays:** Gibt jedes Element auf **genau einer Zeile** aus (Standard: kompaktes JSON, auch wenn Strings `\n` enthalten; mit `-r`: Strings unescaped).
- **Bei Objekten:** Gibt alle **Schlüsselnamen (Keys)** zeilenweise aus (Standard: JSON-escaped `"key"`; mit `-r`: roher Keyname).
- **Empfehlung für Schleifen:** Wenn Array-Elemente Objekte oder mehrzeilige Strings sind, `each` **ohne `-r`** verwenden, damit `1 Zeile = 1 Element` garantiert bleibt.

### `str` — Rohtext $\leftrightarrow$ JSON-String
```sh
shjt str [-i file] [-r]
```
- **Standard:** Liest Rohtext (`stdin` oder `-i file`) und gibt einen gültigen, JSON-escapten String (`"..."`) aus.
- **`-r`:** Parst einen JSON-String und gibt den unescapten Rohtext aus (Exit-Code `1`, falls Input kein JSON-String ist).

### `sh` — Pfade & Struktur inspizieren
```sh
shjt sh [-i file] [-h] [path...]
```
- **Standard:** Gibt das JSON flach im `gron`-Format aus (z. B. `json.choices[0].message.content = "Hallo";`). Ideal in Kombination mit `grep`.
- **`-h`:** Gibt die Pfade direkt in der Aufruf-Syntax von `shjt` aus (z. B. `choices 0 message content = "Hallo"` bzw. ` = []` für das Wurzel-Array). Keys mit Leerzeichen/Sonderzeichen werden automatisch POSIX-sicher `'...'`-gequotet.
- **Hilfe für `sh`:** `shjt sh --help` oder `shjt sh -?`.

---

## Exit-Codes

| Code | Bedeutung |
| :--- | :--- |
| `0` | Erfolg |
| `1` | Pfad nicht gefunden oder unpassender JSON-Typ (z. B. `len` auf Zahl, `each` auf String, `str -r` auf Objekt) |
| `2` | Aufruf-/Optionsfehler, I/O-Fehler oder ungültiges JSON |

---

## Typische POSIX-`sh`-Rezepte

### 1. Verschachtelten Wert auslesen (z. B. LLM-API-Antwort)
```sh
shjt sh -h < resp.json | grep content
# Ausgabe: choices 0 message content = "Hallo"

reply=$(shjt get -r choices 0 message content < resp.json)
```

### 2. JSON sicher aus Shell-Variablen bauen (kein manuelles Escaping)
```sh
payload=$(shjt set -N -s "$user_prompt" messages 0 content \
  | shjt set -s "user" messages 0 role)
```
*(Hinweis: Falls `messages` ein Array statt Objekt sein soll, Basis-JSON mit `printf '{"messages":[]}\n'` starten und `shjt set -j '{"role":"user"}' messages -` anhängen.)*

### 3. Große Datei oder mehrzeiligen Text als String einbetten
```sh
cat build.log | shjt set -N -s - log > payload.json
```

### 4. Über Array von Objekten iterieren und in `sh` filtern
```sh
shjt each < chat.json | while IFS= read -r block; do
    role=$(printf '%s\n' "$block" | shjt get -r role)
    if [ "$role" = "user" ]; then
        printf '%s\n' "$block" | shjt get -r content
    fi
done
```

### 5. Über Objekt-Keys iterieren
```sh
shjt each -r -i config.json server | while IFS= read -r key; do
    val=$(shjt get -i config.json -r server "$key")
    printf '%s=%s\n' "$key" "$val"
done
```

### 6. Datei sicher aktualisieren
```sh
shjt set -i config.json -p -j 8080 server port > config.json.tmp && mv config.json.tmp config.json
```

---

## Bekannte Grenzen (`cJSON`-bedingt)

- **Kein Streaming:** Das gesamte Dokument wird in den RAM geladen (ideal für Configs und API-Payloads, nicht für Multi-GB-Dateien).
- **Zahlenpräzision:** `cJSON` speichert Zahlen intern als `double` (IEEE 754). Ganzzahlen $> 2^{53}$ (z. B. 64-Bit-Snowflake-IDs) verlieren Genauigkeit.
- **Null-Bytes:** `\u0000` innerhalb eines JSON-Strings beendet den String in C vorzeitig.
- **Kein automatisches Erstellen von Arrays:** `set` legt fehlende Zwischenpfade immer als Objekte `{}` an; Arrays müssen vorab existieren (z. B. via `-j '[]'`).

