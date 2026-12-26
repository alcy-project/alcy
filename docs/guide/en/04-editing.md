# Editing Alcy

The compiler is one binary, and the editor support ships inside it: the
same `alcy` that checks a program speaks the Language Server Protocol,
so diagnostics, completion, and navigation come from the compiler the
build runs, not from a second reading of the language that can drift
behind it.

## The language server

`alcy lsp` speaks the protocol over standard input and output. Start it
the way each editor starts a stdio server:

```sh
alcy lsp
```

It answers hover, go to definition, references, completion, inlay
hints, semantic tokens, folding, symbols, call and type hierarchy,
code actions, and diagnostics — the surfaces
[the command reference](/tools/lsp.html) lists. Every answer reads the same
checked package the compiler produces for the buffers the editor has
open.

### Wiring the server

The snippets below start `alcy lsp` for `alcy` files. They assume
`alcy` is on `PATH`.

**Neovim** (0.11+ has a built-in client):

```lua
vim.lsp.config["alcy"] = {
  cmd = { "alcy", "lsp" },
  filetypes = { "alcy" },
}
vim.lsp.enable("alcy")
```

**Helix** — `languages.toml`:

```toml
[[language]]
name = "alcy"
scope = "source.alcy"
file-types = ["alcy"]
language-servers = ["alcy-lsp"]

[language-server.alcy-lsp]
command = "alcy"
args = ["lsp"]
```

**Emacs** — Eglot:

```elisp
(add-to-list 'eglot-server-programs '(alcy-mode . ("alcy" "lsp")))
```

**Vim** — Coc, in `coc-settings.json`:

```json
{
  "languageserver": {
    "alcy": {
      "command": "alcy",
      "args": ["lsp"],
      "filetypes": ["alcy"]
    }
  }
}
```

**Zed** — a custom language server in `settings.json`:

```json
{
  "languages": {
    "Alcy": {
      "language_servers": ["!codeium", "alcy-lsp", "..."]
    }
  },
  "language_servers": {
    "alcy-lsp": {
      "binary": { "path": "alcy", "args": ["lsp"] }
    }
  }
}
```

**VS Code** — no packaged extension ships yet, so the server is wired
through a generic LSP client extension: install one that starts a
stdio server for a file type, and give it `alcy lsp` for `*.al`. The
wiring is the same five lines every such client asks for — command,
arguments, the file type — and a packaged extension, when one lands,
records exactly those.

## The manifest in the editor

The server answers for `alcy.toml` and for the `.toml` files under a
package's `.alcy/` directory as well. The diagnostics an editor shows
while editing a manifest are the compiler's own manifest errors — the
same words `alcy check` prints for the same bytes — and completion
offers the tables a manifest accepts, the keys each table takes, and
the values an enumerable key accepts: the panic spellings, the
booleans, the lint rule ids, and the targets the toolchain knows.
Hover documents each key with what the parser enforces.

A manifest document and a source document answer through one server,
so the wiring above is the whole setup. An editor that also runs a
generic TOML server beside it sees both servers' completions merged;
the plain way to keep the two apart is to give manifest files their own
file type and attach each server to one side of the split. In Neovim:

```lua
vim.filetype.add({
  filename = { ["alcy.toml"] = "alcymainifest" },
  pattern = { [".alcy/.*%.toml"] = "alcymainifest" },
})
```

The language server tables above then attach `alcy` to `alcy` files
and `alcymainifest` to manifest ones, leaving every other `.toml` file
to whatever TOML tooling was already there.

## Highlighting

The tree-sitter grammar lives in the repository's `treesitter/`
directory, with the queries highlighting uses in `treesitter/queries/`.
Editors that speak tree-sitter build the parser from that directory
and read the queries beside it. The grammar's README carries the exact
steps, the Neovim wiring, and the rules the scanner exists to keep. The
grammar is checked against the compiler on every source in the
repository, so highlighting updates in step with the language rather
than with a grammar that drifted.
