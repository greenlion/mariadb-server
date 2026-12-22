/* Copyright (c) 2026, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#ifndef SQL_MVIEW_INCLUDED
#define SQL_MVIEW_INCLUDED

/**
  @file sql/mview.h

  Table-backed materialized views, ported from WarpSQL.

  A materialized view is an ordinary base table (in any storage engine)
  whose .frm file marks it as a materialized view and carries the metadata
  below (EXTRA2_MVIEW).

  Join view (no aggregation): the view table V holds the user's columns plus
  one set of INVISIBLE columns per joined table instance with that
  instance's row key (NULL for a NULL-extended outer join row). A key column
  that the user's columns already hold is not stored twice.

  Aggregate view (GROUP BY, aggregate functions or SELECT DISTINCT): V holds
  one row per group:
    - INVISIBLE group columns, one per GROUP BY expression;
    - an INVISIBLE row count column (COUNT(*) of the group);
    - INVISIBLE state columns, one per Mview_agg_state;
    - the user's columns, STORED generated columns computed from the above.
  A one-row state table next to V (same engine) records the binary log
  position as of which V is exact.

  The standard containers are used here, unlike in most of the server: the
  metadata is shared with the maintenance code, which works on SQL text
  outside of any statement arena.
*/

#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

class THD;

enum class Mview_refresh_mode
{
  MANUAL= 0,      ///< Only REFRESH MATERIALIZED VIEW changes the contents
  SYNCHRONOUS= 1  ///< To be maintained from the binary log
};

/** What the row key of a base table instance is */
enum class Mview_key_kind
{
  PRIMARY,  ///< the PRIMARY KEY of the table
  UNIQUE,   ///< a UNIQUE key of NOT NULL columns (no PRIMARY KEY)
  COLUMNS,  ///< no such key: every column whose values compare exactly
  NONE      ///< aggregate views of tables without such a key
};

/** One instance (alias) of a base table in the view's FROM clause */
struct Mview_table
{
  std::string db;
  std::string table;
  std::string alias;
  Mview_key_kind key_kind= Mview_key_kind::PRIMARY;
  /// On the NULL-supplying side of an outer join
  bool null_supplying= false;
  /// The row key: column names of the base table, in key order
  std::vector<std::string> pk_columns;
  /// Join views: the columns of V that hold the row key, same order
  std::vector<std::string> key_columns;
  /// Every column of the instance that the view references, plus the key
  std::vector<std::string> ref_columns;

  // Set by mview_load_all() only
  /// Positions of pk_columns and ref_columns among the columns of the table
  std::vector<unsigned> pk_ordinals, ref_ordinals;
  bool key_nullable= false;
};

/** One stored aggregate state of an aggregate view */
struct Mview_agg_state
{
  enum Kind
  {
    COUNT= 1,  ///< COUNT(arg)
    SUM,       ///< SUM(arg), always paired with a COUNT of the same arg
    MIN,
    MAX,
    RECOMPUTE  ///< any other aggregate; only full_sql is meaningful
  };
  Kind kind= RECOMPUTE;
  std::string column;    ///< INVISIBLE column of V holding the state
  std::string arg_sql;   ///< The argument as SQL over the join aliases
  std::string full_sql;  ///< The complete aggregate as SQL
  int count_state= -1;   ///< SUM: index of the COUNT state of the argument
};

/**
  Everything that is needed to maintain one materialized view.

  All SQL fragments are complete, printed by the server in a form that
  parses under sql_mode='' and any current schema.
*/
struct Mview_def
{
  std::string db;
  std::string name;
  std::string engine;
  Mview_refresh_mode refresh_mode= Mview_refresh_mode::MANUAL;
  /// Changes every time the view is created, altered or refreshed
  uint64_t epoch= 0;
  /// The view was made but never filled completely
  bool unfilled= false;

  /// The SELECT, for SHOW CREATE
  std::string definition;
  /// The columns of the user
  std::vector<std::string> user_columns;
  bool is_aggregate= false;
  /// Reads a TIMESTAMP: exact only for sessions in UTC
  bool time_zone_dependent= false;

  /// Table instances in FROM clause order
  std::vector<Mview_table> tables;
  /// Index of an instance that is never NULL-extended
  unsigned root= 0;
  /// "FROM <joins>" with the aliases of tables[]
  std::string from_sql;
  /// from_sql with the table of instance N printed as `mv$source$N`
  std::string from_template;
  /// The WHERE condition without the keyword; empty if none
  std::string where_sql;

  // Join views only
  std::string detail_columns;  ///< Column list of V
  std::string detail_select;   ///< "SELECT <exprs>", one per detail column

  // Aggregate views only
  /// The view can be maintained by adding deltas
  bool delta_capable= false;
  std::vector<std::string> group_exprs;
  std::vector<std::string> view_group_columns;
  std::string count_column;
  std::vector<Mview_agg_state> states;
  std::string state_name;  ///< Binary log position table, in schema db

  // Set by mview_load_all() only
  std::string problem;         ///< Why the view cannot be maintained
  bool transactional= false;   ///< Changes of the view can be rolled back
};

/** Schema and name of a table */
typedef std::pair<std::string, std::string> Mview_table_name;

/**
  A foreign key with a referential action. The storage engine changes the
  rows of the referencing table itself: there are no row events for them.
*/
struct Mview_cascade
{
  Mview_table_name parent;
  std::vector<std::string> parent_columns;
  bool on_update= false, on_delete= false;
};

/**
  A table that is read by a view, or whose changes cascade to such a table:
  what is needed to decode its row events. The Table_map event itself does
  not have the signedness and the character sets, unless
  binlog_row_metadata says so.
*/
struct Mview_base_table
{
  std::string engine;
  std::vector<std::string> columns;
  std::vector<bool> is_unsigned;
  std::vector<unsigned> collations;
  /// As in the Table_map event
  std::vector<unsigned char> binlog_types, binlog_metadata, null_bits;
  std::vector<Mview_cascade> cascades;
};

typedef std::map<Mview_table_name, Mview_base_table> Mview_base_tables;

/**
  Load the definitions of all materialized views and describe their base
  tables. The transactional metadata locks that this takes are released by
  the caller.

  @retval true  error, reported in the diagnostics area: try again
*/
bool mview_load_all(THD *thd, std::vector<Mview_def> *views,
                    Mview_base_tables *tables);

/** The schema or the name is not the one of a materialized view any more */
void mview_registry_changed();

/** Is there a thread that maintains the SYNCHRONOUS views */
extern std::atomic<bool> mview_maintainer_running;

/**
  Why this server cannot maintain SYNCHRONOUS views from its binary log.
  @retval NULL  it can
*/
const char *mview_binlog_problem();

/** Incremented when a materialized view is created, dropped, altered or
    refreshed */
extern std::atomic<uint64_t> mview_registry_version;

#endif /* SQL_MVIEW_INCLUDED */
