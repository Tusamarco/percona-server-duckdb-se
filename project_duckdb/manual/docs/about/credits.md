# Credits

DUCKDB_SE, the DuckDB secondary engine for Percona Server for MySQL, is
designed and developed by **Marco Tusa**, with **Clio Annali, an Anthropic
Claude model**, who wrote some of the code, the tests and this manual with
him. Whoever does the work gets the credit, AI or not.

It builds on the work of others:

- [DuckDB](https://duckdb.org/), by Mark Raasveldt, Hannes Mühleisen and the
  DuckDB contributors (MIT license), embedded unchanged as a git submodule.
- [Percona Server for MySQL](https://www.percona.com/mysql/software/percona-server-for-mysql)
  and [MySQL](https://www.mysql.com/), whose secondary engine framework,
  binary log event library and plugin services the plugin uses.
- AliSQL and ShannonBase, whose DuckDB and secondary engine work were
  studied as references.

## License

The plugin is licensed under the GNU General Public License, version 2, as
the server it is part of. Copyright (c) 2026-present, Marco Tusa.
