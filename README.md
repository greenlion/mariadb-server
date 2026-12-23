# MariaDB Server

MariaDB Server is one of the most widely deployed open source relational
 databases. It is built by a global community of contributors together with
the MariaDB Foundation and MariaDB plc, and it powers workloads from small
applications to large-scale production systems.

MariaDB began as a fork of MySQL, led by the original MySQL developers,
and it maintains a high degree of MySQL compatibility. It has since grown
into a database with its own capabilities, including native vector search,
multiple pluggable storage engines, synchronous clustering, and analytical
features, while remaining a straightforward migration target for existing
MySQL deployments.

## Key features

* **Native vector search**. A built-in VECTOR data type with approximate
  nearest-neighbour indexing (HNSW), available since MariaDB 11.8 with
  no extension required.
* **Pluggable storage engines**. InnoDB (default for transactional workloads),
  Aria, MyRocks, ColumnStore for analytics, Spider for sharding, and S3
  for archival, among others.
* **Replication and clustering**. Asynchronous, semi-synchronous, and
  parallel replication with global transaction IDs, plus Galera synchronous
  multi-primary clustering.
* **Advanced SQL**. Common table expressions and recursive CTEs, window
  functions, system-versioned (temporal) tables, sequences, and a broad set
  of JSON functions.
* **MySQL and Oracle compatibility**. Wire-protocol and syntax compatibility
  with MySQL, plus an Oracle SQL mode supporting PL/SQL-style stored routines.
* **Spatial and full-text search**. GIS data types and functions, and built-in
  full-text indexing.
* **Security**. Role-based access control, pluggable authentication (ed25519,
  PAM, GSSAPI, and more), data-at-rest encryption, and TLS for connections.

## WarpSQL

This tree adds the materialized views of WarpSQL, ported to MariaDB Server. A
materialized view stores the result of a query in a table. The port has three
parts:

| Part | What it does | Where |
|---|---|---|
| SQL statements | Create, refresh, alter, show and drop materialized views | the server (`sql/sql_mview.cc`) |
| `MVIEW_REFRESH` | Background thread that keeps views current from the binary log (fast refresh) | `plugin/mview_refresh` |
| `MVIEW_REWRITE` | Answers queries on the base tables from materialized views | `plugin/mview_rewrite` |

Both plugins have alpha maturity. The WARP storage engine is not part of this
tree.

### Quick start

Fast refresh reads the binary log, which must be enabled at startup and use the
`ROW` format:

```ini
[mariadbd]
server-id=1
log-bin
binlog-format=ROW
plugin-load-add=mview_refresh.so
plugin-load-add=mview_rewrite.so
```

On a running server, `INSTALL SONAME 'mview_refresh'` and
`INSTALL SONAME 'mview_rewrite'` load the plugins permanently. Then:

```sql
CREATE TABLE sales (
  id INT PRIMARY KEY, region VARCHAR(20) COLLATE utf8mb4_nopad_bin,
  amount DECIMAL(10,2));
INSERT INTO sales VALUES (1, 'north', 10), (2, 'north', 20), (3, 'south', 5);

CREATE MATERIALIZED VIEW sales_by_region AS
  SELECT region, COUNT(*) AS orders, SUM(amount) AS total
  FROM sales GROUP BY region;

INSERT INTO sales VALUES (4, 'south', 7);
-- After a short delay, the view has the new row and queries can use it
SELECT * FROM sales_by_region;

EXPLAIN SELECT region, AVG(amount) FROM sales GROUP BY region;
SHOW WARNINGS;                    -- the query that reads the view instead
```

### Statements

```sql
CREATE MATERIALIZED VIEW [IF NOT EXISTS] view_name [(column, ...)]
  [ENGINE [=] engine] [REFRESH {SYNCHRONOUS | MANUAL}]
  AS select_statement;
REFRESH MATERIALIZED VIEW view_name;
ALTER MATERIALIZED VIEW view_name REFRESH {SYNCHRONOUS | MANUAL};
SHOW CREATE MATERIALIZED VIEW view_name;
DROP MATERIALIZED VIEW [IF EXISTS] view_name [, ...];
```

* The default refresh mode is `SYNCHRONOUS`, and the default engine is the
  default storage engine. InnoDB is recommended: queries can see intermediate
  states of a view in Aria or MyISAM while it is updated, and the query
  rewriter uses only InnoDB views.
* `CREATE` fills the view. `CREATE` and `REFRESH` block writes to the base
  tables while they run.
* A view is read like a table. It cannot be changed with DML, and it is dropped
  with `DROP MATERIALIZED VIEW`, not `DROP TABLE`. The definition cannot be
  altered; drop the view and create it again.
* An aggregate view keeps its aggregate states in invisible columns, and has a
  small companion table named `<view_name>$mv_state`.
* `CREATE` needs the `CREATE` privilege for the view and `SELECT` on the base
  tables. `REFRESH` and `ALTER` need `ALTER` on the view, and `DROP` needs
  `DROP`. Reading a view needs `SELECT` on the view only.

### What a view can contain

These rules apply to both refresh modes.

**Supported:** base tables, inner and outer joins, `WHERE`, `GROUP BY`,
`SELECT DISTINCT`, all built-in aggregate functions, common table expressions
and derived tables.

**Not supported:**

* recursive common table expressions, `LATERAL`, set operations, and subqueries
  other than derived tables;
* `HAVING`, `ORDER BY`, `LIMIT`, `WITH ROLLUP` and window functions;
* `SELECT DISTINCT` together with `GROUP BY` or aggregate functions;
* expressions that are not deterministic or that depend on the session (such as
  `NOW()` or `RAND()`), stored and loadable functions, and full-text search;
* selected columns that are neither grouped nor aggregated in a query with
  `GROUP BY`;
* views, other materialized views, temporary tables, sequences, system tables
  and system-versioned tables as base tables;
* index hints, partition selection and locking clauses.

If the select list has a name twice, the later column gets a number (`id`,
`id_2`), with a note.

### Common table expressions and derived tables

```sql
CREATE MATERIALIZED VIEW good_regions AS
  WITH totals AS (SELECT region, SUM(amount) AS total FROM sales GROUP BY region)
  SELECT COUNT(*) AS regions, SUM(total) AS total FROM totals WHERE total > 20;
```

* Each common table expression that is used, and each derived table, is stored as
  a hidden materialized view named `<view_name>$mv_d<N>`, which takes space of its
  own. The rules above apply to its query too. Two with the same query share one
  hidden view.
* `REFRESH`, `ALTER` and `DROP` of the view include its hidden views, which cannot
  be refreshed, altered or dropped alone.
* In a `SYNCHRONOUS` view, the changes go through the hidden views in one
  transaction, so InnoDB readers never see the parts at different states.
* The view has the values that the query has when its derived tables are
  materialized (`optimizer_switch='derived_merge=off'`). With merging, the last
  decimal digit can differ if a decimal division in a derived table is used in
  another calculation or comparison.

### Fast refresh views (`REFRESH SYNCHRONOUS`)

The `MVIEW_REFRESH` thread reads the changed rows from the binary log and
applies only those changes to the view. Despite the name of the mode, this
happens after the commit: a view trails its base tables by a short delay, which
`Mview_refresh_lag_seconds` shows.

**Requirements:**

* The `mview_refresh` plugin is loaded and `mview_refresh_enabled` is `ON`.
* The binary log is enabled (`--log-bin`) and is stored in files. With
  `--binlog-storage-engine`, `REFRESH SYNCHRONOUS` is refused; use
  `REFRESH MANUAL`.
* The global `binlog_format` is `ROW`, and sessions that change the base tables
  use it too. The default is `MIXED`, so it has to be set.
* `binlog_row_image` is `FULL` (the default). With other settings, views may
  need complete refreshes.
* Changes to the base tables reach the binary log. Changes made with
  `sql_log_bin=0` are not seen, and schemas excluded by `binlog_do_db` or
  `binlog_ignore_db` cannot be maintained.
* A replica that maintains views needs `--log-slave-updates`.

If the binary log or the plugin is not ready, `CREATE` still succeeds, with a
warning that gives the reason. The view is then not maintained until the
problem is solved; the plugin refreshes it when it starts to follow it.

A primary key on every base table is recommended but not required. Without one,
the plugin uses a `UNIQUE` key of `NOT NULL` columns, or else, in a view without
aggregation, all columns that can be compared exactly.

**How the changes are applied:**

| View | Method |
|---|---|
| Joins without aggregation | The rows that belong to the changed base table rows are computed again |
| `COUNT`, `SUM`, `AVG`, `MIN`, `MAX`, and `STDDEV`/`VARIANCE` of integers and decimals with up to 13 digits, with inner joins | The changes are added to the stored states. A group is computed again when its minimum or maximum is deleted |
| Other aggregate functions, such as `COUNT(DISTINCT)` and `GROUP_CONCAT`, and aggregation over outer joins | The changed groups are computed again |

To compute rows or groups again, the plugin may briefly take read locks on base
tables. `mview_refresh_pin_duty_percent` limits the time it spends on that.

**Some changes need a complete refresh**, which the plugin runs by itself:

* DDL on a base table, including `TRUNCATE TABLE`;
* DML that was logged in statement format;
* changes to a table that a foreign key with `CASCADE`, `SET NULL` or
  `SET DEFAULT` connects to a base table;
* changes to compressed columns, and to temporal columns in the old storage format
  from before MySQL 5.6;
* a transaction that needs more memory than `mview_refresh_transaction_memory`.

A view that cannot be refreshed is marked stale, for example after a column that
it uses was dropped. The reason is written to the error log,
`Mview_refresh_stale_view_list` names the view, and it is not maintained until a
`REFRESH MATERIALIZED VIEW` succeeds.

### Manual refresh views (`REFRESH MANUAL`)

A manual view changes only when `REFRESH MATERIALIZED VIEW` runs, which computes
the whole view again. It needs neither the binary log nor a plugin. Use it for
data that may be out of date, or when the changes are so many that one complete
refresh is cheaper:

```sql
CREATE MATERIALIZED VIEW sales_report REFRESH MANUAL AS
  SELECT region, MAX(amount) AS largest FROM sales GROUP BY region;

REFRESH MATERIALIZED VIEW sales_report;
```

`ALTER MATERIALIZED VIEW ... REFRESH` changes the mode at any time. A view that
becomes `SYNCHRONOUS` is refreshed once by the plugin and maintained from then
on. The event scheduler can run `REFRESH` regularly.

### Query rewriter

With the `mview_rewrite` plugin loaded, a `SELECT` on the base tables that can
be computed from a materialized view reads the view instead. No change to the
query is needed. Rewriting is on by default;
`SET GLOBAL mview_rewrite_enabled=OFF` turns it off for new sessions. The view
matching follows Goldstein and Larson, *Optimizing Queries Using Materialized
Views* (SIGMOD 2001).

**What is rewritten:**

* queries with inner joins, `WHERE`, `GROUP BY`, `HAVING`, `DISTINCT`,
  `ORDER BY` and `LIMIT`;
* aggregates with the same groups as the view, or with coarser ones: a view with
  totals per day and region can answer a query for totals per region. Values such
  as `COUNT(DISTINCT)` need the same groups;
* queries for only some of the rows of a view, or with more tables than the view
  has: the other tables are joined to it;
* common table expressions, uncorrelated subqueries and derived tables, each on
  its own;
* a statement that is the query of a view with common table expressions or derived
  tables. Its text has to be the same, except for white space, comments and the
  letter case of reserved words, and so do the default schema, the `sql_mode` and
  the character sets of the session. `SELECT *` is not recognized;
* prepared statements. Each execution checks again that the views may be used.

**When a view is used:**

* A `SYNCHRONOUS` view in InnoDB is used while the plugin maintains it. A session
  that has committed a change does not read views until the change has been
  applied to them, so it always sees its own changes. Changes of other sessions
  can be missing for the length of the delay.
* A `MANUAL` view is used only with `mview_rewrite_use_manual_views=ON`, and the
  result is as old as its last refresh.
* The user needs `SELECT` on the view and on the whole of every base table;
  privileges for single columns are not enough.
* A view that reads `TIMESTAMP` columns is used only by sessions whose time zone
  is UTC.

**What is not rewritten:**

* queries and views with outer joins, correlated subqueries, window functions,
  `WITH ROLLUP`, `NATURAL` and `USING` joins;
* queries with aggregate functions such as `GROUP_CONCAT` or `JSON_ARRAYAGG`.
  One such function in a view also keeps the whole view from being used;
* statements in stored programs, `INSERT ... SELECT`, `SELECT ... INTO` and
  locking reads;
* queries in a transaction that has already changed data, under `LOCK TABLES`, or
  with the isolation level `SERIALIZABLE`;
* queries with the SQL modes `ANSI_QUOTES`, `NO_BACKSLASH_ESCAPES` or `ORACLE`;
* `LIKE` and functions on a string column that the view groups by, unless its
  collation is binary without padding, such as `utf8mb4_nopad_bin`.

The plugin does not compare costs: if a view matches, it is used.

A rewritten query has a note with the SQL that was executed, and `EXPLAIN` shows
its plan. To find out why a view is not used:

```sql
SET mview_rewrite_trace=ON;
SELECT region, SUM(amount) FROM sales GROUP BY region;
SHOW WARNINGS;
```

[plugin/mview_rewrite/README](plugin/mview_rewrite/README) has the complete
rules.

### System variables

**`MVIEW_REFRESH`** (all global; all but `mview_refresh_lock_wait_timeout` can be
changed at run time):

| Variable | Default | Description |
|---|---|---|
| `mview_refresh_enabled` | `ON` | Maintain the `SYNCHRONOUS` views. `OFF` pauses; `ON` continues from the same position |
| `mview_refresh_batch_rows` | `10000` | Changed rows after which the transactions read so far are applied |
| `mview_refresh_batch_transactions` | `1000` | Transactions after which the transactions read so far are applied |
| `mview_refresh_transaction_memory` | `1073741824` | Approximate memory, in bytes, for the changed rows of one transaction. The views of a larger one are refreshed completely |
| `mview_refresh_in_list_chunk_size` | `1000` | Keys or rows in one statement of the plugin |
| `mview_refresh_idle_wait_timeout` | `1000` | Milliseconds to wait for new changes before settings and views are checked again |
| `mview_refresh_lock_wait_timeout` | `60` | Lock wait timeout of the plugin in seconds; it tries again after a timeout. Can only be set at startup |
| `mview_refresh_retry_limit` | `3` | Attempts to apply changes after an error, before the view is refreshed completely |
| `mview_refresh_pin_lock_wait_timeout` | `1` | Seconds to wait for read locks on base tables; the plugin tries again later |
| `mview_refresh_pin_duty_percent` | `10` | Share of the time that may be spent waiting for and holding read locks on base tables |

**`MVIEW_REWRITE`** (all global and session):

| Variable | Default | Description |
|---|---|---|
| `mview_rewrite_enabled` | `ON` | Rewrite queries |
| `mview_rewrite_use_manual_views` | `OFF` | Also use `MANUAL` views, which can be out of date |
| `mview_rewrite_use_foreign_keys` | `ON` | Use views that have more tables than the query, if foreign keys guarantee the same rows. Turn it off if foreign keys may be violated (`foreign_key_checks=0`) |
| `mview_rewrite_partial` | `ON` | Let a view replace some of the tables of a query |
| `mview_rewrite_use_filter_tree` | `ON` | Find candidate views with an index; `OFF` tests every view |
| `mview_rewrite_trace` | `OFF` | Add notes on why each view is used or not |

### Status variables

`SHOW GLOBAL STATUS LIKE 'mview%'` shows them all. The most useful ones:

| Variable | Description |
|---|---|
| `Mview_refresh_state` | What the plugin is doing. `disabled: ...` gives the reason why views are not maintained |
| `Mview_refresh_lag_seconds` | How far the views are behind |
| `Mview_refresh_maintained_views` | Number of views that are maintained |
| `Mview_refresh_stale_views`, `Mview_refresh_stale_view_list` | Views that need a `REFRESH` by hand |
| `Mview_refresh_full_refreshes` | Complete refreshes run by the plugin |
| `Mview_refresh_apply_errors` | Errors while changes were applied |
| `Mview_rewrite_statements` | Statements that were considered for rewriting |
| `Mview_rewrite_rewritten` | Statements that were rewritten |
| `Mview_rewrite_views` | Views known to the rewriter |

### Replication, backup and compatibility

* The statements for materialized views are replicated; the rows of the views are
  not. A replica fills each view from its own tables, and needs the plugin to
  maintain it.
* `mariadb-binlog` knows the statements. `--skip-materialized-views` leaves them
  out, for servers without materialized views. With `--disable-log-bin`, the
  output ends with a `REFRESH` of the `SYNCHRONOUS` views that it creates.
* `mariadb-dump` does not know materialized views yet and dumps them as plain
  tables. Save their definitions with `SHOW CREATE MATERIALIZED VIEW`.
* MariaDB servers without this feature cannot open the tables of materialized
  views. Drop the views before moving a data directory to such a server.

### Tests

Run these in the `mysql-test` directory of the build:

```sh
./mtr --suite=mview,mview_refresh,mview_rewrite
```

## Documentation

* [Project home, community, and getting involved](https://mariadb.org)
* [Reference manual and release notes](https://mariadb.com/docs/)
* [MariaDB compared to MySQL](https://mariadb.com/docs/release-notes/community-server/about/compatibility-and-differences/mariadb-vs-mysql-features)

## Releases

MariaDB Server follows a yearly long-term support (LTS) model alongside
quarterly rolling releases. Binary LTS releases are maintained for three years
and are recommended for production; rolling releases deliver new features
sooner with a shorter support window.

For the current version and full history, see
 [Releases](https://github.com/MariaDB/server/releases) and
 the [MariaDB release calendar](https://mariadb.org/mariadb/all-releases/).

## Installing

Packages and installation instructions for all supported platforms are
available at [https://mariadb.org/download/](https://mariadb.org/download/).

## Building from source

To build MariaDB from source and run the test suite, follow the
[developer guide](https://mariadb.org/get-involved/getting-started-for-developers/get-code-build-test/)

It covers building the code correctly, running the MariaDB testing framework,
and choosing the right branch to target for contributions.

## Contributing

Contributions are welcome, from code and documentation to bug reports and
reviews. See [CONTRIBUTING.md](CONTRIBUTING.md) to
get started, and [CODING_STANDARDS.md](CODING_STANDARDS.md)
for code style. Contributors and community members are recognised in
[CREDITS](CREDITS).

## Getting help

* [Zulip chat](https://mariadb.zulipchat.com/)
* [Maria Discuss mailing list](https://lists.mariadb.org/postorius/lists/discuss.lists.mariadb.org/)
* [Bug reports](https://jira.mariadb.org)
* Security vulnerabilities: see [SECURITY.md](SECURITY.md)

## Licensing

MariaDB Server is licensed under version 2 of the GNU General Public
License (GPLv2), without the "any later version" clause. This is inherited from
MySQL. License information is in the [COPYING](COPYING)
file, and third-party license information is in the
[THIRDPARTY](THIRDPARTY) file.

## About MariaDB Foundation

MariaDB is brought to you by the MariaDB Foundation and MariaDB plc.
The MariaDB Foundation is the custodian of the MariaDB Server codebase,
ensuring it stays open and that anyone can contribute.
See [CREDITS](CREDITS) for details on the Foundation
and the people developing MariaDB.

MySQL, the base of MariaDB, is a product and trademark of Oracle Corporation, Inc.
