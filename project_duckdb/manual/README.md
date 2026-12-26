# DuckDB_SE reference manual: source

Copyright (c) 2026-present, Marco Tusa. GPL v2.

The source of the reference manual published at
https://tusamarco.github.io/percona-server-duckdb-se/ (MkDocs with the
Material theme, as the Percona Server documentation).

| Path | Content |
|---|---|
| `mkdocs.yml` | Site configuration and navigation |
| `docs/` | The pages (Markdown); `docs/tutorial.md` includes `../TUTORIAL.md` as it is |
| `docs/reference/data/variables.yml`, `status.yml` | Descriptions of the system and status variables |
| `docs/reference/data/server_*.tsv` | The variables as a running server shows them (defaults, scope) |
| `tools/gen_reference.py` | Builds `docs/reference/variables.md` and `status.md` |

## When the code changes

The manual follows the code: a change that adds, removes or changes a
feature updates the pages that describe it in the same step.

A system or status variable added, removed or changed:

```bash
cd project_duckdb/manual
# 1. the description: docs/reference/data/variables.yml or status.yml
# 2. the server's values, from a fresh server with the plugin loaded and
#    no duckdb_ variable set beyond the two mandatory ones (the dump
#    records the values as defaults; a path set on a test server would be
#    published as the default):
python3 tools/gen_reference.py dump --mysql "mysql -S <socket> -uroot"
# 3. the reference pages
python3 tools/gen_reference.py build
```

`build` reads the variable definitions in `storage/duckdb/` too and fails
when the code, the server dump and the descriptions do not name the same
variables, so a variable cannot be left out.

## Build and check

```bash
python3 -m venv ~/mkdocs-venv
~/mkdocs-venv/bin/pip install mkdocs-material
cd project_duckdb/manual
~/mkdocs-venv/bin/mkdocs serve            # preview on http://127.0.0.1:8000
~/mkdocs-venv/bin/mkdocs build --strict   # fails on a broken link or anchor
```

## Publish

The site is served by GitHub Pages from the `gh-pages` branch of the fork,
which holds only the built site:

```bash
cd project_duckdb/manual
~/mkdocs-venv/bin/mkdocs gh-deploy --strict --remote-name origin
```

Pages are live about a minute later.
