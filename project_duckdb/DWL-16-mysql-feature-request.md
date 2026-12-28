# Feature request for MySQL: SET_VAR for plugin and component variables

Draft (DWL#16, 2026-12-27), to open at https://bugs.mysql.com (category
"MySQL Server: Optimizer", severity S4 "Feature request"). Marco opens it;
nothing here is sent anywhere by us.

Copyright (c) 2026-present, Marco Tusa.

---

**Synopsis:** Allow SET_VAR optimizer hint for plugin and component system
variables

**Version:** 9.7.4 (also 8.4, 8.0)

**Description:**

The SET_VAR hint can set only server built-in variables flagged
HINT_UPDATEABLE. A session variable registered by a plugin or a component
can never be set with it: `System_variable_tracker::is_hint_updateable()`
(sql/set_var.h) returns true only for `m_tag == STATIC`, and plugin and
component variables have `m_tag == PLUGIN`. There is also no flag a plugin
can set to declare a variable safe for SET_VAR (the PLUGIN_VAR_* flags in
include/mysql/components/services/bits/system_variables_bits.h have none).

The hint is then ignored with warning 3637 (ER_NOT_HINT_UPDATABLE_VARIABLE)
and the statement runs with the session value. Two consequences:

1. Plugins and components cannot offer per-statement settings, although
   SET_VAR is the documented way to scope a setting to one statement
   without changing the session (and the only one usable from a tool that
   sends single statements, a connection pool or a proxy).
2. When the variable changes what a query returns (for example a variable
   choosing which rows a storage or secondary engine exposes), an ignored
   hint gives a different result with only a warning, which applications
   rarely read.

This affects InnoDB too: its session variables are plugin variables, so
for example innodb_lock_wait_timeout cannot be set with SET_VAR, while a
per-statement lock wait timeout is a common need.

**How to repeat:**

```sql
SELECT /*+ SET_VAR(innodb_lock_wait_timeout = 1) */ 1;
SHOW WARNINGS;
-- Warning 3637 Variable 'innodb_lock_wait_timeout' cannot be set using
-- SET_VAR hint.
```

(The same with any session variable of a third-party plugin or component,
declared with MYSQL_THDVAR_* or through the component system variable
registration service.)

**Suggested fix:**

1. A new flag, e.g. `PLUGIN_VAR_HINTUPDATEABLE`, in
   `system_variables_bits.h`, added to `PLUGIN_VAR_MASK`; valid only for
   session (THDVAR) variables. The author of the plugin or component
   declares that the variable is safe to change for one statement.
2. `sys_var::is_hint_updateable()` made virtual; `sys_var_pluginvar`
   overrides it to return `plugin_var->flags & PLUGIN_VAR_HINTUPDATEABLE`.
3. `System_variable_tracker::is_hint_updateable()` also accepts
   `m_tag == PLUGIN`, resolving the variable (under the plugin lock, as
   `access_system_variable()` does) and asking it.
4. Flag the built-in engines' session variables that are safe per
   statement. Percona Server flags innodb_lock_wait_timeout,
   innodb_ft_enable_stopword, innodb_ft_user_stopword_table,
   innodb_tmpdir, myisam_sort_buffer_size and myisam_stats_method.

Percona Server for MySQL 8.4 and 9.7 ship this change (the flag value
0x100000, and the changes in sql/set_var.h and sql/sql_plugin_var.h
above), used by InnoDB, MyISAM and MyRocks there.

Existing plugins are unaffected: without the flag nothing changes.
