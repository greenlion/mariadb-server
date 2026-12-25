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

  Hidden views: every common table expression and every derived table of a
  definition is a materialized view of its own, <view>$mv_d<N>, in the schema
  of the view. The definition reads its table as a base table, so every
  view is one query block of tables, a join view or an aggregate view. The
  hidden views are made, filled, altered and dropped with the view that owns
  them. A common table expression or a derived table that occurs twice is one
  hidden view.

  The standard containers are used here, unlike in most of the server: the
  metadata is shared with the maintenance code, which works on SQL text
  outside of any statement arena.
*/

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

class THD;
struct LEX;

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
  /// The table of a hidden view of the same view
  bool hidden= false;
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
  /**
    The end of the binary log when CREATE or REFRESH filled the view, with the
    base tables locked: every change of them before it is in the view. The
    file is without the directory; empty if it is not known.
  */
  std::string filled_file;
  uint64_t filled_pos= 0;

  /// The SELECT, for SHOW CREATE
  std::string definition;
  /// The columns of the user
  std::vector<std::string> user_columns;
  bool is_aggregate= false;
  /// Reads a TIMESTAMP: exact only for sessions in UTC
  bool time_zone_dependent= false;

  /// A hidden view: the name of the view that it belongs to
  std::string owner;
  /**
    The hidden views in the order in which they are filled: a view after
    those that it reads. They have the epoch and the refresh mode of the
    view; if not, a statement was interrupted by a crash.
  */
  std::vector<std::string> hidden_views;
  /// A view with hidden views: the SELECT as the user wrote it, the default
  /// schema and mview_query_settings() of the session
  std::string query_text, query_db, query_settings;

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

  // Set by CREATE only
  /// A hidden view: the length and the decimals of the columns that would be
  /// DOUBLE(M,D) columns, and are DOUBLE columns so as not to be rounded
  std::map<std::string, std::pair<unsigned, unsigned>> double_columns;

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

/** What the meaning of the text of a query depends on, except for the default
    schema: equal for two sessions in which the text is the same query */
std::string mview_query_settings(THD *thd);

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

/* ------------------------------------------------------------------ */
/* Which views are current: told by the thread that maintains them     */
/* ------------------------------------------------------------------ */

/** A view that is kept current */
struct Mview_maintained
{
  std::string db, name;
  uint64_t epoch;
  bool operator==(const Mview_maintained &other) const
  { return epoch == other.epoch && db == other.db && name == other.name; }
};

/** Replace the list of the views that are kept current */
void mview_set_maintained(std::vector<Mview_maintained> views);
/** Is this version of the view kept current */
bool mview_is_maintained(const std::string &db, const std::string &name,
                         uint64_t epoch);
/** Changes with the list of mview_set_maintained() */
extern std::atomic<uint64_t> mview_maintained_version;

/**
  The maintained views have every transaction before this position.
  @param file         name of the binary log file; empty: not known
  @param reset_count  MYSQL_BIN_LOG::get_reset_master_count()
*/
void mview_set_applied_position(const std::string &file, uint64_t pos,
                                uint64_t reset_count);

/** The session has written a transaction to the binary log, at this
    position */
void mview_note_commit(THD *thd, const char *file, uint64_t pos);
/** Do the maintained views have what the session has committed */
bool mview_session_is_applied(THD *thd);

/* ------------------------------------------------------------------ */
/* Query rewrite                                                       */
/* ------------------------------------------------------------------ */

/**
  What the rewrite of a prepared statement depends on, except for the tables
  and the parameters. When it changes, the statement is matched again.
*/
struct Mview_rewrite_state
{
  uint64_t registry= 0, maintained= 0, session= 0;
  bool operator==(const Mview_rewrite_state &other) const
  {
    return registry == other.registry && maintained == other.maintained &&
           session == other.session;
  }
};

/** A statement that reads materialized views in the place of base tables */
struct Mview_rewrite
{
  std::string sql;
  /// The parameter of the original statement for every parameter of sql
  std::vector<unsigned> params;
  /// A SYNCHRONOUS view is read
  bool synchronous= false;
  struct Table
  {
    std::string db, name, version;
  };
  /// The views, and the base tables that they replace
  std::vector<Table> tables;
  /// Not possible now, but perhaps the next time
  bool try_again= false;
};

/**
  Rewrites SELECT statements to read materialized views: a plugin. The
  functions are called by any session, and never fail the statement.
*/
class Mview_rewriter
{
public:
  virtual ~Mview_rewriter()= default;
  /**
    May the statements of the session be rewritten.
    @param[out] state
  */
  virtual bool may_rewrite(THD *thd, Mview_rewrite_state *state)= 0;
  /**
    Find a rewrite.
    @param lex       the parse tree of the statement; not resolved
    @param text      its text
    @param prepared  a prepared statement: the rewrite does not depend on
                     what the session has committed
    @retval true     found
  */
  virtual bool rewrite(THD *thd, LEX *lex, const char *text, size_t length,
                       bool prepared, Mview_rewrite *result)= 0;
  /** Can the rewrite of a prepared statement be executed now */
  virtual bool is_valid(THD *thd, const Mview_rewrite &rewrite)= 0;
  /** A rewritten statement is executed */
  virtual void executed()= 0;
  /** Explain in a note why the statement is not executed rewritten */
  virtual void trace(THD *thd, const char *why)= 0;
};

/** The rewriter that is loaded; NULL waits until the old one is not used */
void mview_set_rewriter(Mview_rewriter *rewriter);

/**
  Keeps the rewriter loaded while it is used. The test costs nothing when
  there is no rewriter.
*/
class Mview_rewriter_guard
{
  Mview_rewriter *m_rewriter;
  static Mview_rewriter *acquire();
  static void release();
public:
  Mview_rewriter_guard() :m_rewriter(is_loaded() ? acquire() : nullptr) {}
  ~Mview_rewriter_guard()
  {
    if (m_rewriter)
      release();
  }
  Mview_rewriter_guard(const Mview_rewriter_guard&)= delete;
  Mview_rewriter_guard &operator=(const Mview_rewriter_guard&)= delete;
  explicit operator bool() const { return m_rewriter; }
  Mview_rewriter *operator->() const { return m_rewriter; }
  static bool is_loaded();
};

/**
  Rewrite the statement in thd->lex, a SELECT that is parsed and not
  resolved. Then thd->lex is the rewritten statement.
  @retval true  error (reported)
*/
bool mview_rewrite_statement(THD *thd);

/** A note with the statement that is executed */
void mview_note_rewritten(THD *thd, const std::string &sql);

/**
  Parse a statement into a LEX of its own and call the function with it.
  Errors and warnings are not reported.
  @param placeholders  it may have ? parameters
  @retval true  it does not parse
*/
bool mview_parse(THD *thd, const char *sql, size_t length, bool placeholders,
                 const std::function<void(LEX*)> &function);

#endif /* SQL_MVIEW_INCLUDED */
