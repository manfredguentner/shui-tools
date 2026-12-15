
# `shjt` — Minimalist JSON Tool for POSIX `sh`

`shjt` is a small C99 command-line utility (based on `cJSON`) that bridges JSON and POSIX shell scripts (`sh`) using standard streams (`stdin`/`stdout`).

Program logic such as loops, conditions, and filtering deliberately remains in the shell script. `shjt` is responsible only for safely parsing, extracting, modifying, and escaping JSON data.

---

## Important Rules for LLMs & Script Authors

1. **Do not use `jq` path syntax.** Paths are always specified as **individual command-line arguments**, separated by spaces:
   - Wrong: `shjt get .choices[0].message`
   - Correct: `shjt get choices 0 message`

2. **Array indices are zero-based** (`0`, `1`, `2`, ...).

3. **POSIX `sh` only.** All examples work without Bash extensions such as `[[ ... ]]`, `<<<`, or shell arrays.

4. **Never overwrite files in place.**
   `shjt set -i f.json ... > f.json` truncates the file before it is read.
   Always use a temporary file:

   ```sh
   shjt set -i f.json ... > f.tmp && mv f.tmp f.json
   ```

5. **Keys beginning with `-`.**
   If an object key starts with `-` (for example `-flag`), insert `--` before the path:

   ```sh
   shjt get -- -flag
   ```

6. **Subcommand `sh` and option `-h`.**
   For all commands except `sh`, `-h` displays help.
   For `shjt sh`, `-h` enables `shjt` path output format.
   To display help for `sh`, use:

   ```sh
   shjt sh --help
   ```

   or

   ```sh
   shjt sh -?
   ```

---

## Command Overview

| Command | Purpose | Syntax |
|----------|----------|----------|
| `get` | Read a value or subtree | `shjt get [-i file] [-r\|-S] [-p] [path...]` |
| `set` | Write or insert a value or subtree | `shjt set [-i file \| -N] (-s str \| -j json) [-p] [path...]` |
| `del` | Delete a key or array element | `shjt del [-i file] [-p] path...` |
| `len` | Get length of an array, object, or string | `shjt len [-i file] [path...]` |
| `each` | Output array elements or object keys line by line | `shjt each [-i file] [-r] [path...]` |
| `str` | Escape or unescape a string as JSON | `shjt str [-i file] [-r]` |
| `sh` | Flatten paths and values for exploration | `shjt sh [-i file] [-h] [path...]` |

---

## Path Resolution

- A path consists of zero or more positional arguments following the options.
- If the current node is an **object**, the argument is interpreted as an **exact, case-sensitive key**.
- If the current node is an **array**, the argument must be a non-negative integer index (`0`, `1`, ...).
- An **empty path** refers to the root document.

---

## Command Reference

### `get` — Read Values and Subtrees

```sh
shjt get [-i file] [-r | -S] [-p] [path...]
```

- **Default (without `-r` or `-S`)**: Outputs valid, compact JSON. Strings are enclosed in `"` and JSON-escaped (`"Max\n\"Boss\""`).
- **`-r` (Raw / Unescaped)**: Outputs strings without surrounding quotes and with actual control characters (such as newlines). Numbers, booleans, `null`, objects, and arrays are emitted as compact JSON.
- **`-S` (Stringify)**: Serializes the target node, including entire objects or arrays, as a JSON-escaped string (`{"a":1}` → `"{\"a\":1}"`). Useful for embedding JSON payloads.
- **`-p` (Pretty)**: Formats JSON output with indentation and line breaks.
- **`-i file`**: Reads JSON from `file` instead of `stdin` (`-` means `stdin`).
- **Note:** `-r` and `-S` are mutually exclusive.

### `set` — Write Values and Subtrees

```sh
shjt set [-i file | -N] (-s str | -j json) [-p] [path...]
```

- **Input document:** Read from `stdin`, from `-i file`, or start with a new empty object via `-N`. (`-N` and `-i` are mutually exclusive.)
- **`-s str` (Raw String):** Treats `str` as plain text and automatically stores it as a JSON string.
- **`-j json` (JSON Literal/Subtree):** Parses `json` as JSON (`42`, `true`, `null`, `"abc"`, `[1,2]`, `{"a":1}`).
- **Read value from `stdin` (`-s -` or `-j -`):** Reads arbitrarily large or multiline input from `stdin`. Requires `-i file` or `-N` to provide the base document.
- **Automatic Object Creation and Array Append:**
  - Missing intermediate path elements are created automatically as `{}`.
  - If the target is an existing array, a final path segment of `-` appends a new element:

    ```sh
    shjt set -s "new" items -
    ```

  - An existing numeric index (`0 .. len-1`) replaces the corresponding array element.
  - An empty path replaces the entire root document.

### `del` — Delete Entries

```sh
shjt del [-i file] [-p] path...
```

- Deletes the specified object key or array element.
- At least one path segment is required.

### `len` — Determine Length

```sh
shjt len [-i file] [path...]
```

- **Array:** Number of elements.
- **Object:** Number of keys.
- **String:** Length in **bytes** (`strlen`; not necessarily the number of Unicode characters in UTF-8).
- For numbers, booleans, or `null`, `len` exits with status code `1`.

### `each` — Iterate from POSIX Shell

```sh
shjt each [-i file] [-r] [path...]
```

- **Arrays:** Outputs one element per line (compact JSON by default, even if strings contain `\n`; with `-r`, strings are unescaped).
- **Objects:** Outputs one key name per line (JSON-escaped by default, raw with `-r`).
- **Recommendation:** When iterating arrays containing objects or multiline strings, use `each` **without `-r`** to guarantee that one line always represents exactly one element.

### `str` — Raw Text ↔ JSON String

```sh
shjt str [-i file] [-r]
```

- **Default:** Reads raw text from `stdin` or `-i file` and outputs a valid JSON string.
- **`-r`:** Parses a JSON string and outputs the unescaped contents. Returns exit status `1` if the input is not a JSON string.

### `sh` — Explore Structure and Paths

```sh
shjt sh [-i file] [-h] [path...]
```

- **Default:** Outputs flattened JSON in a format similar to `gron`.

  Example:

  ```text
  json.choices[0].message.content = "Hello";
  ```

  This is especially useful together with `grep`.

- **`-h`:** Outputs paths in native `shjt` argument format:

  ```text
  choices 0 message content = "Hello"
  ```

  or

  ```text
   = []
  ```

  for a root array.

  Keys containing spaces or special characters are automatically quoted using POSIX-safe single quotes.

- **Help for `sh`:**

  ```sh
  shjt sh --help
  ```

  or

  ```sh
  shjt sh -?
  ```

---

## Exit Status

| Code | Meaning |
|--------|--------|
| `0` | Success |
| `1` | Path not found or incompatible JSON type (for example `len` on a number, `each` on a string, `str -r` on an object) |
| `2` | Usage error, option error, I/O error, or invalid JSON |

---

## Common POSIX `sh` Recipes

### 1. Read a Nested Value (for Example an LLM API Response)

```sh
shjt sh -h < resp.json | grep content
# Output: choices 0 message content = "Hello"

reply=$(shjt get -r choices 0 message content < resp.json)
```

### 2. Safely Build JSON from Shell Variables

```sh
payload=$(shjt set -N -s "$user_prompt" messages 0 content \
  | shjt set -s "user" messages 0 role)
```

*Note:* If `messages` should be an array rather than an object, start with a base document containing an array and append elements:

```sh
printf '{"messages":[]}\n' |
shjt set -j '{"role":"user"}' messages -
```

### 3. Embed a Large File or Multiline Text as a JSON String

```sh
cat build.log | shjt set -N -s - log > payload.json
```

### 4. Iterate Through an Array of Objects and Filter in `sh`

```sh
shjt each < chat.json | while IFS= read -r block; do
    role=$(printf '%s\n' "$block" | shjt get -r role)
    if [ "$role" = "user" ]; then
        printf '%s\n' "$block" | shjt get -r content
    fi
done
```

### 5. Iterate Through Object Keys

```sh
shjt each -r -i config.json server | while IFS= read -r key; do
    val=$(shjt get -i config.json -r server "$key")
    printf '%s=%s\n' "$key" "$val"
done
```

### 6. Safely Update a File

```sh
shjt set -i config.json -p -j 8080 server port \
    > config.json.tmp && mv config.json.tmp config.json
```

---

## Credits

JSON parsing and serialization are provided by `cJSON`, originally written by Dave Gamble and maintained by the cJSON contributors.

https://github.com/DaveGamble/cJSON

---

## Known Limitations (Inherited from `cJSON`)

- **No streaming parser:** The entire document is loaded into memory. Suitable for configuration files and API payloads, but not multi-gigabyte data sets.
- **Numeric precision:** `cJSON` stores numbers internally as IEEE-754 `double` values. Integers larger than `2^53` may lose precision.
- **NUL bytes:** `\u0000` inside a JSON string terminates the underlying C string prematurely.
- **No automatic array creation:** Missing path segments created by `set` are always objects (`{}`). Arrays must already exist, for example:

```sh
shjt set -N -j '[]' items
```

or

```sh
printf '{"items":[]}\n' | ...
```

