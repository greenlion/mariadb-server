/* Copyright (c) 2026, Justin Swanhart and contributors.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA */

/**
  @file plugin/mview_refresh/mview_daemon.cc

  The MVIEW_REFRESH daemon plugin: one background thread that reads the
  binary log of this server and keeps the SYNCHRONOUS materialized views (see
  sql/mview.h) up to date. Ported from the WARP_MVIEW plugin of WarpSQL.

  Reader
  ------
  The thread reads the binary log files up to binlog_end_pos and waits on the
  condition of the binary log when it has caught up. A transaction can be
  read before it is committed in the storage engines. Since the views are
  computed from the base tables, the thread does not look at the tables
  before that: see MYSQL_BIN_LOG::wait_for_engine_commits().

  The changed rows of complete transactions are collected per base table into
  a batch. A batch is applied when there is nothing more to read, or when it
  is big enough.

  Only a binary log in files is supported, not --binlog-storage-engine: the
  positions of the views are positions in files.

  Applying
  --------
  Every view is changed in a transaction of its own, which is not written to
  the binary log.

  Join views are recomputed by the row key of their root table. This is
  idempotent, so a batch may be replayed after a crash. When all the views
  are committed the position of the reader is saved in the state file
  (datadir/mview_refresh.state), where it continues after a restart.

  Aggregate views get the deltas of the changed rows, or their changed groups
  are computed again; see "Aggregate views" below.

  Views that the daemon has not followed without a gap (because it did not
  run, or because the view was MANUAL) are "adopted" with a REFRESH
  MATERIALIZED VIEW.

  Changes without row events
  --------------------------
  When a base table is changed by a statement in the binary log (DDL, or DML
  in statement format), or by a foreign key with a referential action, which
  the storage engine executes without telling anybody, the views of the table
  are refreshed completely.
*/

#define MYSQL_SERVER 1
#include <my_global.h>
#include "sql_priv.h"
#include "sql_class.h"
#include "sql_base.h"
#include "sql_parse.h"
#include "sql_prepare.h"
#include "sql_repl.h"
#include "rpl_filter.h"
#include "rpl_mi.h"
#include "rpl_utility.h"
#include "slave.h"
#include "log.h"
#include "log_event.h"
#include "mysqld.h"
#include "protocol.h"
#include "transaction.h"
#include "tztime.h"
#include "mview_rows.h"
#include <mysql/plugin.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <fcntl.h>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace mview_refresh {

typedef std::chrono::steady_clock Clock;
typedef std::vector<std::string> String_vector;

/* ------------------------------------------------------------------ */
/* System variables                                                    */
/* ------------------------------------------------------------------ */

static my_bool sv_enabled;
static ulong sv_batch_rows, sv_batch_transactions, sv_in_list_chunk_size;
static ulong sv_idle_wait_timeout, sv_lock_wait_timeout, sv_retry_limit;
static ulong sv_pin_lock_wait_timeout, sv_pin_duty_percent;
static ulonglong sv_transaction_memory;

static MYSQL_SYSVAR_BOOL(enabled, sv_enabled, PLUGIN_VAR_OPCMDARG,
  "Maintain the SYNCHRONOUS materialized views from the binary log. OFF "
  "pauses the daemon; it continues from its position when turned ON again",
  NULL, NULL, TRUE);

static MYSQL_SYSVAR_ULONG(batch_rows, sv_batch_rows, PLUGIN_VAR_RQCMDARG,
  "Number of changed rows of the base tables after which the transactions "
  "read so far are applied. They are always applied when there is nothing "
  "more to read",
  NULL, NULL, 10000, 1, 100000000, 0);

static MYSQL_SYSVAR_ULONG(batch_transactions, sv_batch_transactions,
  PLUGIN_VAR_RQCMDARG,
  "Number of transactions after which the transactions read so far are "
  "applied",
  NULL, NULL, 1000, 1, 100000000, 0);

static MYSQL_SYSVAR_ULONGLONG(transaction_memory, sv_transaction_memory,
  PLUGIN_VAR_RQCMDARG,
  "Memory for the changed rows of one transaction, about. The views of a "
  "transaction that needs more are refreshed completely",
  NULL, NULL, 1ULL << 30, 1ULL << 16, ULONGLONG_MAX, 0);

static MYSQL_SYSVAR_ULONG(in_list_chunk_size, sv_in_list_chunk_size,
  PLUGIN_VAR_RQCMDARG, "Number of keys or rows in one statement of the daemon",
  NULL, NULL, 1000, 1, 100000, 0);

static MYSQL_SYSVAR_ULONG(idle_wait_timeout, sv_idle_wait_timeout,
  PLUGIN_VAR_RQCMDARG,
  "Milliseconds the daemon waits for the binary log to grow before it looks "
  "at mview_refresh_enabled and at the materialized views again",
  NULL, NULL, 1000, 10, 3600000, 0);

static MYSQL_SYSVAR_ULONG(lock_wait_timeout, sv_lock_wait_timeout,
  PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
  "lock_wait_timeout and innodb_lock_wait_timeout of the daemon, in seconds. "
  "A statement that times out is retried",
  NULL, NULL, 60, 1, 31536000, 0);

static MYSQL_SYSVAR_ULONG(retry_limit, sv_retry_limit, PLUGIN_VAR_RQCMDARG,
  "Number of times the changes of a view are applied again after an error "
  "that is not a lock wait timeout or a deadlock, before the view is "
  "refreshed (and marked stale if that fails as well)",
  NULL, NULL, 3, 1, 1000, 0);

static MYSQL_SYSVAR_ULONG(pin_lock_wait_timeout, sv_pin_lock_wait_timeout,
  PLUGIN_VAR_RQCMDARG,
  "Seconds the daemon waits for read locks on the base tables of views that "
  "are computed from them. New writers wait behind the request, so it is "
  "short; the daemon tries again later",
  NULL, NULL, 1, 1, 31536000, 0);

static MYSQL_SYSVAR_ULONG(pin_duty_percent, sv_pin_duty_percent,
  PLUGIN_VAR_RQCMDARG,
  "The share of the time, in percent, that the daemon may spend waiting for "
  "and holding read locks on base tables. Up to one second of it is saved "
  "while the locks are not needed",
  NULL, NULL, 10, 1, 100, 0);

static struct st_mysql_sys_var *daemon_variables[]=
{
  MYSQL_SYSVAR(enabled),
  MYSQL_SYSVAR(batch_rows),
  MYSQL_SYSVAR(batch_transactions),
  MYSQL_SYSVAR(transaction_memory),
  MYSQL_SYSVAR(in_list_chunk_size),
  MYSQL_SYSVAR(idle_wait_timeout),
  MYSQL_SYSVAR(lock_wait_timeout),
  MYSQL_SYSVAR(retry_limit),
  MYSQL_SYSVAR(pin_lock_wait_timeout),
  MYSQL_SYSVAR(pin_duty_percent),
  NULL
};

/* ------------------------------------------------------------------ */
/* Status                                                              */
/* ------------------------------------------------------------------ */

struct Status
{
  std::mutex mutex;                             // for the strings
  std::string state, read_file, applied_file, stale_list;
  std::atomic<ulonglong> read_pos{0}, applied_pos{0}, transactions{0},
    batches{0}, rows{0}, statements{0}, pins{0}, pin_failures{0},
    pin_lock_us{0}, snapshots{0}, full_refreshes{0}, apply_errors{0},
    views{0}, stale_views{0};
  /* Commit times of the newest transaction that was read and applied */
  std::atomic<time_t> last_read{0}, last_applied{0};
  std::atomic<bool> caught_up{true};
  /// RESET MASTER since then makes the applied position void
  std::atomic<uint64> reset_count{0};
};
static Status status;

static void set_state(const char *state)
{
  std::lock_guard<std::mutex> guard(status.mutex);
  status.state= state;
}

template <std::string Status::*str>
static int show_string(MYSQL_THD, struct st_mysql_show_var *var, void *buff,
                       struct system_status_var *, enum enum_var_type)
{
  std::lock_guard<std::mutex> guard(status.mutex);
  var->type= SHOW_CHAR;
  var->value= buff;
  strmake((char*) buff, (status.*str).c_str(), SHOW_VAR_FUNC_BUFF_SIZE - 1);
  return 0;
}

template <std::atomic<ulonglong> Status::*number>
static int show_number(MYSQL_THD, struct st_mysql_show_var *var, void *buff,
                       struct system_status_var *, enum enum_var_type)
{
  var->type= SHOW_ULONGLONG;
  var->value= buff;
  *(ulonglong*) buff= status.*number;
  return 0;
}

/** The applied position, unless the binary log has started anew */
static int show_applied_file(MYSQL_THD thd, struct st_mysql_show_var *var,
                             void *buff, struct system_status_var *ssv,
                             enum enum_var_type scope)
{
  show_string<&Status::applied_file>(thd, var, buff, ssv, scope);
  if (status.reset_count != mysql_bin_log.get_reset_master_count())
    *(char*) buff= 0;
  return 0;
}

static int show_lag(MYSQL_THD, struct st_mysql_show_var *var, void *buff,
                    struct system_status_var *, enum enum_var_type)
{
  longlong lag= 0;
  const time_t read= status.last_read, applied= status.last_applied;
  if (!status.caught_up || read != applied)
  {
    if (const time_t base= applied ? applied : read)
      lag= MY_MAX((longlong) (my_time(0) - base), 0);
  }
  var->type= SHOW_ULONGLONG;
  var->value= buff;
  *(ulonglong*) buff= (ulonglong) lag;
  return 0;
}

static struct st_mysql_show_var status_variables[]=
{
  SHOW_FUNC_ENTRY("state", &show_string<&Status::state>),
  SHOW_FUNC_ENTRY("binlog_file", &show_string<&Status::read_file>),
  SHOW_FUNC_ENTRY("binlog_position", &show_number<&Status::read_pos>),
  SHOW_FUNC_ENTRY("applied_binlog_file", &show_applied_file),
  SHOW_FUNC_ENTRY("applied_binlog_position",
                  &show_number<&Status::applied_pos>),
  SHOW_FUNC_ENTRY("transactions_applied", &show_number<&Status::transactions>),
  SHOW_FUNC_ENTRY("batches_applied", &show_number<&Status::batches>),
  SHOW_FUNC_ENTRY("rows_applied", &show_number<&Status::rows>),
  SHOW_FUNC_ENTRY("statements", &show_number<&Status::statements>),
  SHOW_FUNC_ENTRY("pins", &show_number<&Status::pins>),
  SHOW_FUNC_ENTRY("pin_failures", &show_number<&Status::pin_failures>),
  SHOW_FUNC_ENTRY("pin_lock_microseconds", &show_number<&Status::pin_lock_us>),
  SHOW_FUNC_ENTRY("pin_snapshots", &show_number<&Status::snapshots>),
  SHOW_FUNC_ENTRY("full_refreshes", &show_number<&Status::full_refreshes>),
  SHOW_FUNC_ENTRY("apply_errors", &show_number<&Status::apply_errors>),
  SHOW_FUNC_ENTRY("maintained_views", &show_number<&Status::views>),
  SHOW_FUNC_ENTRY("stale_views", &show_number<&Status::stale_views>),
  SHOW_FUNC_ENTRY("stale_view_list", &show_string<&Status::stale_list>),
  SHOW_FUNC_ENTRY("lag_seconds", &show_lag),
  {NULL, NULL, SHOW_UNDEF}
};

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

enum Log_level { LOG_NOTE, LOG_WARN, LOG_ERR };

static void log_message(Log_level level, const std::string &text)
{
  switch (level) {
  case LOG_NOTE:
    sql_print_information("MVIEW_REFRESH: %s", text.c_str());
    break;
  case LOG_WARN:
    sql_print_warning("MVIEW_REFRESH: %s", text.c_str());
    break;
  case LOG_ERR:
    sql_print_error("MVIEW_REFRESH: %s", text.c_str());
    break;
  }
}

static std::string quote(const std::string &name)
{
  std::string out= "`";
  for (char c : name)
  {
    if (c == '`')
      out.push_back('`');
    out.push_back(c);
  }
  out.push_back('`');
  return out;
}

static std::string qualified(const std::string &db, const std::string &name)
{
  return quote(db) + "." + quote(name);
}

static std::string qualified(const Mview_table_name &name)
{
  return qualified(name.first, name.second);
}

static std::string to_hex(const std::string &in)
{
  std::string out;
  append_hex(&out, (const uchar*) in.data(), in.size());
  return out;
}

static bool from_hex(const std::string &in, std::string *out)
{
  out->clear();
  if (in.size() % 2)
    return true;
  for (size_t i= 0; i < in.size(); i++)
  {
    const char c= in[i];
    const int digit= c >= '0' && c <= '9' ? c - '0' :
                     c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (digit < 0)
      return true;
    if (i % 2)
      out->back()= (char) (out->back() * 16 + digit);
    else
      out->push_back((char) digit);
  }
  return false;
}

/** FNV-1a: the same after a restart, it is stored in the state file */
static ulonglong hash_string(const std::string &data, ulonglong hash)
{
  for (uchar c : data)
    hash= (hash ^ c) * 1099511628211ULL;
  return (hash ^ 0xff) * 1099511628211ULL;
}

static std::string file_name(const std::string &file)
{
  return file.c_str() + dirname_length(file.c_str());
}

static bool is_ident_char(uchar c)
{
  return my_isalnum(&my_charset_latin1, c) || c == '_' || c == '$' ||
         c >= 0x80;
}

/** Find an identifier in a statement as a whole word, without case */
static bool find_word(const char *query, size_t length,
                      const std::string &word, size_t *at)
{
  const size_t n= word.size();
  for (; n && *at + n <= length; (*at)++)
  {
    if (!strncasecmp(query + *at, word.data(), n) &&
        (!*at || !is_ident_char(query[*at - 1])) &&
        (*at + n == length || !is_ident_char(query[*at + n])))
      return true;
  }
  return false;
}

/**
  Does a statement name a table: with its schema before it, or without a
  schema when the table is in the current schema of the statement.

  A string or a comment that has the name matches as well: a refresh too
  many does no harm.
*/
static bool mentions_table(const char *query, size_t length,
                           const Mview_table_name &table,
                           const std::string &default_db)
{
  const bool in_default_db= default_db.empty() ||
                            !strcasecmp(default_db.c_str(),
                                        table.first.c_str());
  /* A name with a backtick is written differently in the statement */
  if (table.first.find('`') != std::string::npos ||
      table.second.find('`') != std::string::npos)
    return true;
  auto skip_spaces= [query](size_t at)
  {
    while (at && my_isspace(&my_charset_latin1, query[at - 1]))
      at--;
    return at;
  };
  for (size_t found= 0; find_word(query, length, table.second, &found);
       found++)
  {
    size_t at= found;
    if (at && query[at - 1] == '`')
      at--;
    at= skip_spaces(at);
    if (!at || query[at - 1] != '.')
    {
      if (in_default_db)
        return true;
      continue;
    }
    size_t end= skip_spaces(at - 1), begin;
    if (end && query[end - 1] == '`')
    {
      begin= --end;
      while (begin && query[begin - 1] != '`')
        begin--;
    }
    else
    {
      begin= end;
      while (begin && is_ident_char(query[begin - 1]))
        begin--;
    }
    if (begin == end ||
        (end - begin == table.first.size() &&
         !strncasecmp(query + begin, table.first.data(), end - begin)))
      return true;
  }
  return false;
}

/** The first words of a statement in upper case, without comments */
static String_vector leading_words(const char *query, size_t length,
                                   size_t max_words)
{
  String_vector words;
  size_t i= 0;
  while (i < length && words.size() < max_words)
  {
    const uchar c= query[i];
    if (c == '/' && i + 1 < length && query[i + 1] == '*')
    {
      /* The text of an executable comment is part of the statement */
      if (i + 2 < length && (query[i + 2] == '!' || query[i + 2] == 'M'))
      {
        i+= 3;
        while (i < length && (query[i] == '!' ||
                              my_isdigit(&my_charset_latin1, query[i])))
          i++;
        continue;
      }
      for (i+= 2; i + 1 < length && !(query[i] == '*' && query[i + 1] == '/');)
        i++;
      i+= 2;
    }
    else if (c == '#' || (c == '-' && i + 1 < length && query[i + 1] == '-'))
    {
      while (i < length && query[i] != '\n')
        i++;
    }
    else if (is_ident_char(c))
    {
      std::string word;
      for (; i < length && is_ident_char(query[i]); i++)
        word.push_back((char) my_toupper(&my_charset_latin1, query[i]));
      words.push_back(word);
    }
    else
      i++;
  }
  return words;
}

/* ------------------------------------------------------------------ */
/* The changes read from the binary log                                */
/* ------------------------------------------------------------------ */

/** Changed rows of one base table, in binary log order */
struct Table_changes
{
  /// The columns that the cells of the rows are, ascending
  std::vector<unsigned> columns;
  std::vector<Row_change> rows;

  int slot(unsigned ordinal) const
  {
    for (size_t i= 0; i < columns.size(); i++)
      if (columns[i] == ordinal)
        return (int) i;
    return -1;
  }
};

/** A position in the binary log; file without the directory */
struct Position
{
  std::string file;
  my_off_t pos= 0;
  bool operator==(const Position &o) const
  { return file == o.file && pos == o.pos; }
  std::string print() const { return file + ":" + std::to_string(pos); }
};

struct Changes
{
  std::map<Mview_table_name, Table_changes> tables;
  /**
    Tables that were changed without rows that can be used, and the end of
    the last such change in the binary log: a view that was filled after it
    has it, see Daemon::is_filled_after(). An empty position is not known.
  */
  std::map<Mview_table_name, Position> refresh_tables;
  /// Changes that cannot be attributed to tables
  bool refresh_all= false;
  /// DDL in the transaction (CREATE ... SELECT): load the views again
  bool reload= false;
  size_t rows= 0, bytes= 0;
  /// Counts the requests for refreshes, also for the same table
  size_t requests= 0;

  bool empty() const
  {
    return tables.empty() && refresh_tables.empty() && !refresh_all && !reload;
  }

  /**
    The rows of the table cannot be used, for this reason or another.
    @param end  the changes of the table up to now are before this position
  */
  void refresh_table(const Mview_table_name &name,
                     const Position &end= Position())
  {
    auto res= refresh_tables.emplace(name, end);
    if (!res.second && (end.file.empty() || !res.first->second.file.empty()))
      res.first->second= end;                   // else it stays unknown
    requests++;
    auto it= tables.find(name);
    if (it != tables.end())
    {
      rows-= it->second.rows.size();
      for (const Row_change &row : it->second.rows)
        bytes-= row.bytes();
      tables.erase(it);
    }
  }

  void refresh_everything()
  {
    refresh_all= true;
    requests++;
  }

  /** The rows need too much memory: refresh the views instead */
  void drop_rows(const Position &end= Position())
  {
    while (!tables.empty())
      refresh_table(Mview_table_name(tables.begin()->first), end);
  }

  /**
    Append the changes of transaction number trx.
    @param end  the end of the transaction, or empty
  */
  void merge(Changes *from, unsigned trx, const Position &end)
  {
    for (auto &entry : from->tables)
    {
      Table_changes &to= tables[entry.first];
      if (!to.rows.empty() && to.columns != entry.second.columns)
      {
        /* The columns that are decoded changed in between */
        from->refresh_tables[entry.first];
        continue;
      }
      to.columns= entry.second.columns;
      for (Row_change &row : entry.second.rows)
      {
        row.trx= trx;
        bytes+= row.bytes();
        to.rows.push_back(std::move(row));
      }
      rows+= entry.second.rows.size();
    }
    for (const auto &entry : from->refresh_tables)
      refresh_table(entry.first, end);
    if (from->refresh_all)
      refresh_everything();
    *from= Changes();
  }
};

/** Complete transactions that are read and not applied */
struct Batch
{
  Changes changes;
  size_t transactions= 0;
  bool reload= false;   ///< Load the views before the batch is applied (DDL)
  bool close= false;    ///< Stop reading and apply now
  bool xa_commit= false;
  bool has_xa= false;   ///< An XA COMMIT was read, see Daemon::change_end()
  bool has_end= false;
  Position end;         ///< A transaction boundary
  time_t last_commit= 0;
  std::vector<Position> trx_ends;

  bool has_work() const { return !changes.empty() || reload || transactions; }
};

/** A table whose row events are read */
struct Tracked_table
{
  const Mview_base_table *base;
  std::vector<unsigned> columns;        ///< that are decoded
  bool is_base= false;                  ///< a maintained view reads it
  /// Views read `child`, whose rows change with the rows of this table
  struct Child
  {
    Mview_table_name table;
    bool on_update, on_delete;
    std::vector<unsigned> columns;
  };
  std::vector<Child> children;
};

/**
  The distinct old and new row keys of the changed rows of one table, as SQL
  literals: "1" or "(1,'a')". Keys with a NULL are kept apart: they are
  compared with <=>, not with IN.
*/
struct Key_sets
{
  typedef std::unordered_set<std::string> Keys;
  Keys old_keys, new_keys, old_null_keys, new_null_keys;
  std::string problem;
  bool empty() const
  {
    return old_keys.empty() && new_keys.empty() && old_null_keys.empty() &&
           new_null_keys.empty();
  }
};

/** What the daemon remembers about a view in the state file */
struct Known_view
{
  /// 0: the one it has when it is seen again
  ulonglong epoch= 0, signature= 0;
  bool stale= false;
};

/** A view and what is needed to maintain it */
struct View
{
  Mview_def def;
  Mview_table_name key;
  std::string name;                     ///< `db`.`name`
  ulonglong signature= 0;
  bool maintained= false;               ///< SYNCHRONOUS, usable, not stale
  bool needs_refresh= false;            ///< REFRESH before anything else
  /// Changes of the view can be rolled back
  bool transactional= true;

  /* Temporary tables */
  bool tmp_ready= false;
  std::vector<std::string> delta;       ///< per table instance
  std::string key_table;                ///< join views
  std::vector<std::string> key_cols;    ///< its columns, quoted
  std::string gd, gs, nv, rg;           ///< aggregate views

  /*
    Join views: the transactions of the batch that it has. Applying them
    again does no harm.
  */
  unsigned applied_trx= 0;

  /* Aggregate views */
  std::string state_table;
  bool pos_valid= false;
  Position pos;                         ///< The view is exact as of here
  bool force_pin= false;                ///< A MIN or MAX lost its value
  bool snapshot_class= false;           ///< It and its base tables: InnoDB
  bool no_snapshot= false;

  /*
    Hidden views (see "Trees of views")
  */
  /// A view with hidden views: these and the view itself, in the order in
  /// which they are changed. Empty for other views, and for hidden ones.
  std::vector<View*> tree;
  /// A hidden view: its rows that the running transaction deleted and
  /// inserted, as a delta table, and their number
  std::string changed_rows;
  ulonglong changed_count= 0;

  std::vector<std::string> all_tmp_tables() const
  {
    std::vector<std::string> res= delta;
    for (const std::string *table : {&key_table, &gd, &gs, &nv, &rg,
                                     &changed_rows})
      if (!table->empty())
        res.push_back(*table);
    return res;
  }
  bool join_where() const
  { return !def.is_aggregate && !def.where_sql.empty(); }
};

struct Sql_error
{
  uint code= 0;
  std::string message;
  std::string print() const { return std::to_string(code) + " " + message; }
};

/** Rows of a result; first: the value is NULL */
typedef std::vector<std::pair<bool, std::string>> Result_row;
typedef std::vector<Result_row> Result_rows;

/**
  Collects the rows of a result as text. The values are taken before they go
  into a packet: select_send writes packets only for a client.
*/
class Protocol_rows final :public Protocol_text
{
  Result_rows *m_rows;
  void add(bool is_null, const char *str, size_t length)
  {
    if (m_rows)
      m_rows->back().emplace_back(is_null, std::string(str, length));
  }
public:
  Protocol_rows(THD *thd_arg, Result_rows *rows)
   :Protocol_text(thd_arg), m_rows(rows)
  {}
  bool send_result_set_metadata(List<Item> *, uint) override { return false; }
  enum enum_protocol_type type() override { return PROTOCOL_DISCARD; }
  void prepare_for_resend() override
  {
    Protocol_text::prepare_for_resend();
    if (m_rows)
      m_rows->emplace_back();
  }
  bool store_null() override
  {
    add(true, "", 0);
    return Protocol_text::store_null();
  }
  bool write() override { return false; }
protected:
  bool send_ok(uint, uint, ulonglong, ulonglong, const char *) override
  { return false; }
  bool send_eof(uint, uint) override { return false; }
  bool send_error(uint, const char *, const char *) override { return false; }
  bool net_store_data(const uchar *from, size_t length) override
  {
    add(false, (const char*) from, length);
    return false;
  }
  bool net_store_data_cs(const uchar *from, size_t length,
                         CHARSET_INFO *fromcs, CHARSET_INFO *tocs) override
  {
    String to;
    uint errors;
    if (to.copy((const char*) from, length, fromcs, tocs, &errors))
      return true;
    add(false, to.ptr(), to.length());
    return false;
  }
};

/**
  OK       done
  STOP     the daemon stops
  RESTART  apply the batch again, after the views are loaded again
  REPIN    apply the batch again, with the base tables locked
  FAILED   the view is stale now
*/
enum class Result { OK, STOP, RESTART, REPIN, FAILED };

static PSI_stage_info stage_running= {0, "Maintaining materialized views", 0};
static PSI_stage_info stage_waiting=
{0, "Waiting for the binary log to be updated", 0};

static std::atomic<bool> stop_requested{false};
/** The session of the thread, for deinit() to wake it */
static std::mutex session_mutex;
static THD *session= NULL;

/* ------------------------------------------------------------------ */
/* The daemon                                                          */
/* ------------------------------------------------------------------ */

class Daemon
{
public:
  void run(void *stack_base);

private:
  /* Session */
  bool create_session(void *stack_base);
  void destroy_session();
  bool should_stop() const
  { return stop_requested || abort_loop; }
  void absorb_kill();
  void pause(ulong milliseconds);
  bool exec(const std::string &sql, Sql_error *error,
            Result_rows *rows= NULL);
  bool exec_number(const std::string &sql, Sql_error *error,
                   ulonglong *number);
  bool copy_rows(const std::string &select, size_t columns,
                 const std::string &insert, Sql_error *error);
  bool end_transaction(bool commit, Sql_error *error= NULL);
  void log_limited(Log_level level, const std::string &key,
                   const std::string &text);

  /* State file */
  void load_state();
  void save_state(bool clean= false);
  void publish_stale();
  void publish_maintained();
  void set_serving(bool on);
  void publish_applied();

  /* Views */
  bool load_views();
  std::string setup_view(View *view);
  /// The last load_views() has not found a hidden view
  bool hidden_view_missing= false;
  std::string link_tree(View *root, bool *torn, bool *missing);
  void track(const Mview_table_name &name, const std::set<unsigned> &columns);
  void drop_tmp_tables(View *view);
  void mark_stale(View *view, const std::string &reason,
                  bool new_epoch= false);
  void mark_in_sync(View *view);

  /* Reader */
  bool check_requirements();
  bool init_position();
  bool open_reader(const std::string &file, my_off_t pos, std::string *why);
  void close_reader();
  void lost_position(const std::string &why);
  void forget_position();
  bool next_file(std::string *why);
  void wait_for_binlog(ulong milliseconds);
  enum class Read { BATCH, IDLE, FAILED, STOP };
  Read read_batch(std::string *why);
  void process_event(Log_event *ev);
  void process_table_map(Table_map_log_event *ev);
  void process_rows(Rows_log_event *ev);
  void process_query(const Query_log_event *ev);
  void process_fragment(const Partial_rows_log_event *ev);
  void refresh_children(const Tracked_table &table, Changes *to);
  void add_transaction(Changes *changes, time_t when);
  void clear_batch();
  void commit_transaction(time_t when);
  void discard_transaction();
  Position reader_position() const
  { return {file_name(linfo.log_file_name), my_b_tell(&cache)}; }

  /* Applying */
  Result apply_batch(bool allow_defer);
  Result after_error(const Sql_error &error, uint *attempt, bool *give_up,
                     const char *what, const View &view);
  Result apply_view(View *view, bool allow_defer, bool *waits);
  bool is_refreshed(const View &view) const
  {
    auto done= refreshed.find(view.key);
    return done != refreshed.end() && done->second == batch.changes.requests;
  }
  Result refresh_view(View *view, const std::string &reason);
  bool create_delta_table(const Mview_table &table, const std::string &name,
                          Sql_error *error);
  bool fill_delta(const View &view, size_t instance, size_t *count,
                  std::string *why_not, Sql_error *error);
  bool is_applied(const View &view, const Row_change &row) const;

  /* Join views */
  void make_key_sets(const View &view, std::vector<Key_sets> *keys) const;
  bool join_needs_pin(const View &view) const;
  Result apply_join_view(View *view, bool allow_defer, bool *waits);
  bool apply_join_once(View *view, const std::vector<Key_sets> &keys,
                       Sql_error *error, std::string *why_not);
  bool ensure_key_table(View *view, Sql_error *error);
  bool insert_keys(const std::string &head, const std::string &tail,
                   const Key_sets::Keys &keys, bool as_values, bool single,
                   Sql_error *error);
  bool insert_null_keys(const std::string &head, const std::string &lhs,
                        const Key_sets::Keys &keys, Sql_error *error);
  bool insert_hidden_keys(const View &view, size_t instance,
                          const std::string &changed_rows,
                          const std::string &insert_k, Sql_error *error);

  /* Aggregate views */
  enum class Outcome { DONE, NEED_PIN, NEED_REFRESH };
  Result apply_agg_view(View *view, bool allow_defer, bool *waits);
  bool widen_doubles(const std::string &table, Sql_error *error);
  bool apply_agg_once(View *view, bool commit, Sql_error *error,
                      Outcome *outcome, std::string *why, bool *advanced);
  bool ensure_agg_tables(View *view, Sql_error *error);
  bool apply_delta(View *view, const std::vector<size_t> &changed,
                   Sql_error *error, Outcome *outcome);
  bool apply_recompute(View *view, const std::vector<size_t> &changed,
                       Sql_error *error, Outcome *outcome);
  bool recompute_groups(const View &view, Sql_error *error);
  void load_index_files();
  int file_ordinal(const std::string &file) const;
  bool is_after(const Position &a, const Position &b) const;
  bool read_view_position(View *view, bool for_update, Sql_error *error);
  /**
    The position for Changes::refresh_table() of what was read up to now. Not
    after XA COMMIT: a view may have been filled after it was written to the
    binary log and before it was committed in the storage engines.
  */
  Position change_end() const
  { return batch.has_xa ? Position() : reader_position(); }
  bool is_filled_after(const Mview_def &def, const Position &pos) const;
  bool position_usable(const View &view) const
  { return view.pos_valid && file_ordinal(view.pos.file) >= 0; }
  bool has_new_rows(const View &view) const;

  /* Trees of views */
  const View *hidden_view(const Mview_table &table) const
  {
    auto it= table.hidden ? views_by_name.find({table.db, table.table}) :
                            views_by_name.end();
    return it == views_by_name.end() ? NULL : it->second;
  }
  bool needs_lock(const View &view) const;
  bool needs_lock_alone(const View &view) const;
  bool ensure_changed_rows(View *view, Sql_error *error);
  bool capture_rows(View *view, const std::string &alias,
                    const std::string &from, const char *sign,
                    Sql_error *error);
  Result apply_tree(View *root, bool allow_defer, bool *waits);
  bool apply_tree_once(View *root, Sql_error *error, Outcome *outcome,
                       std::string *why);

  static bool reads_base_tables(const View &view)
  {
    return view.force_pin || !view.def.delta_capable ||
           view.def.tables.size() != 1;
  }

  /* Locking of base tables */
  typedef std::set<Mview_table_name> Table_names;
  void tables_to_pin(Table_names *tables) const;
  bool is_pinned(const View &view) const;
  bool pin_allowed(ulong *wait_ms);
  bool lock_tables(const Table_names &tables, bool wait);
  bool acquire_pin(const Table_names &tables, bool wait);
  void unlock_tables();
  void release_pin();
  void begin_snapshot();
  Result apply_snapshot_views();
  bool wait_for_xa_commits();

  THD *thd= NULL;
  std::string last_failed_sql;
  std::map<std::string, std::pair<Clock::time_point, ulong>> limited_logs;

  /* State file */
  bool have_saved= false;
  Position saved;
  /// When the file of the saved position was made: a file with the same name
  /// after RESET MASTER is another one
  time_t saved_created= 0;
  bool refresh_all_pending= false;
  /*
    A view in an engine without transactions may have a part of the changes
    of a batch: after a crash, and after an error in the middle. It must be
    refreshed.
  */
  bool torn= false, clean_start= true;
  std::map<Mview_table_name, Known_view> known;
  Clock::time_point last_save;
  bool state_dirty= false;

  /* Views */
  bool views_loaded= false, ever_loaded= false;
  uint64_t registry_version= 0;
  /**
    The views were current at some time since the daemon has started or was
    paused: from then on they are at most behind by the delay of the daemon,
    and may be used to answer queries.
  */
  bool serving= false;
  time_t serving_since= 0;
  std::vector<View> views;
  std::map<Mview_table_name, View*> views_by_name;
  Mview_base_tables base_tables;
  std::map<Mview_table_name, Tracked_table> tracked;
  /// The views before the last load: were they followed
  std::map<Mview_table_name, bool> previous_views;

  /* Reader */
  File file= -1;
  IO_CACHE cache;
  Format_description_log_event *fdev= NULL;
  LOG_INFO linfo;
  time_t file_created= 0;
  uint64 reset_count= 0;
  my_off_t limit= 0;            ///< Read up to here; 0: look again
  uint read_failures= 0;
  std::string problem_logged;
  bool target_set= false;       ///< Read exactly up to target
  Position target;

  /* The transaction that is read */
  bool in_trx= false, trx_prepared= false;
  std::string trx_xid;
  Changes trx;
  std::map<std::string, Changes> prepared;
  std::string fragments;        ///< of a fragmented row event
  uint32 next_fragment= 0;
  struct Table_map
  {
    Mview_table_name name;
    std::unique_ptr<table_def> def;
    bool usable;
  };
  std::unordered_map<ulonglong, Table_map> table_maps;

  Batch batch;
  String_vector index_files;
  bool deferred= false;         ///< Views wait for a pin
  /// Views that were refreshed while the batch is applied, with the number
  /// of requests at that time
  std::map<Mview_table_name, size_t> refreshed;

  /* Pin */
  std::vector<MDL_ticket*> pin_tickets;
  Table_names pinned_tables;
  Clock::time_point pin_time;
  bool snapshot_open= false;
  std::vector<View*> snapshot_views;
  double pin_budget_us= 0;
  bool pin_budget_started= false;
  Clock::time_point pin_budget_time;
};

/* ------------------------------------------------------------------ */
/* Session                                                             */
/* ------------------------------------------------------------------ */

bool Daemon::create_session(void *stack_base)
{
  if (!(thd= new THD(next_thread_id())))
    return true;
  thd->thread_stack= stack_base;
  thd->store_globals();
  thd->system_thread= SYSTEM_THREAD_GENERIC;
  thd->security_ctx->skip_grants();
  thd->set_command(COM_DAEMON);
  thd->real_id= pthread_self();
  thd->init_for_queries();
  thd->set_time();
  /* The daemon tries again, a user would get an error */
  thd->mdl_context.set_preferred_victim();

  /* As Internal_session in sql_mview.cc */
  thd->mview_maintenance= true;
  thd->variables.sql_mode= 0;
  /* Every server maintains its views from its own binary log */
  thd->variables.option_bits&= ~(OPTION_BIN_LOG | OPTION_SAFE_UPDATES);
  thd->variables.option_bits|= OPTION_BIN_TMP_LOG_OFF | OPTION_BIG_SELECTS |
                               OPTION_NOT_AUTOCOMMIT;
  thd->server_status&= ~SERVER_STATUS_AUTOCOMMIT;
  thd->variables.character_set_client= &my_charset_utf8mb4_general_ci;
  thd->variables.character_set_results= &my_charset_utf8mb4_general_ci;
  thd->variables.collation_connection= &my_charset_utf8mb4_general_ci;
  thd->update_charset();
  thd->variables.select_limit= HA_POS_ERROR;
  thd->variables.time_zone= my_tz_OFFSET0;
  thd->variables.tx_isolation= ISO_READ_COMMITTED;
  thd->tx_isolation= ISO_READ_COMMITTED;
  thd->variables.lock_wait_timeout= sv_lock_wait_timeout;
  thd->variables.max_statement_time= 0;
  /* Longer values become NULL in the functions of copy_rows() */
  thd->variables.max_allowed_packet= 1024 * 1024 * 1024;

  server_threads.insert(thd);
  {
    std::lock_guard<std::mutex> guard(session_mutex);
    session= thd;
  }
  THD_STAGE_INFO(thd, stage_running);
  /* They fail without InnoDB, which is all right */
  for (const char *sql : {"SET SESSION innodb_lock_wait_timeout=",
                          "SET SESSION innodb_strict_mode=0 -- "})
    exec(sql + std::to_string(sv_lock_wait_timeout), NULL);
  return false;
}


void Daemon::destroy_session()
{
  {
    std::lock_guard<std::mutex> guard(session_mutex);
    session= NULL;
  }
  server_threads.erase(thd);
  thd->set_status_var_init(clear_for_new_connection);
  delete thd;
  thd= NULL;
}


/** A KILL by a user ends the statement of the daemon, not the daemon */
void Daemon::absorb_kill()
{
  if (thd->killed && !stop_requested && !abort_loop)
    thd->reset_killed();
}


void Daemon::pause(ulong milliseconds)
{
  const Clock::time_point until= Clock::now() +
                                 std::chrono::milliseconds(milliseconds);
  while (!should_stop() && Clock::now() < until)
    my_sleep(20000);
}


/** A message that may repeat: once a minute for the same key */
void Daemon::log_limited(Log_level level, const std::string &key,
                         const std::string &text)
{
  const Clock::time_point now= Clock::now();
  if (limited_logs.size() > 1000)
    limited_logs.clear();
  auto &entry= limited_logs[key];
  if (entry.second && now - entry.first < std::chrono::seconds(60))
  {
    entry.second++;
    return;
  }
  log_message(level, entry.second > 1 ?
              text + " (" + std::to_string(entry.second - 1) +
              " more times since the last message)" : text);
  entry= {now, 1};
}


/**
  Execute a statement.
  @retval true  error
*/
bool Daemon::exec(const std::string &sql, Sql_error *error, Result_rows *rows)
{
  status.statements++;
  thd->reset_for_next_command();
  thd->set_query_id(next_query_id());
  thd->set_time();
  thd->query_cache_is_applicable= 0;
  if (rows)
    rows->clear();

  bool res= true;
  {
    LEX_STRING text= {const_cast<char*>(sql.c_str()), sql.size()};
    Protocol_rows protocol(thd, rows);
    Ed_connection connection(thd);
    if (!thd->killed)
      res= connection.execute_direct(&protocol, text);
    if (res)
    {
      last_failed_sql= sql.substr(0, 1000);
      if (error)
      {
        if (connection.is_error())
        {
          error->code= connection.get_last_errno();
          error->message= connection.get_last_error();
        }
        else if (thd->is_error())
        {
          error->code= thd->get_stmt_da()->sql_errno();
          error->message= thd->get_stmt_da()->message();
        }
        if (thd->killed)
          error->code= ER_QUERY_INTERRUPTED;
        else if (!error->code)
          error->code= ER_UNKNOWN_ERROR;
      }
    }
  }
  DBUG_EXECUTE_IF("mview_refresh_log",
                  sql_print_information("MVIEW_REFRESH: %s: %s",
                                        res ? "FAILED" : "ok", sql.c_str()););
  thd->clear_error();
  thd->cleanup_after_query();
  thd->set_query(CSET_STRING());
  free_root(thd->mem_root, MYF(MY_KEEP_PREALLOC));
  return res;
}


/** The first column of the first row; 0 if there is no row */
bool Daemon::exec_number(const std::string &sql, Sql_error *error,
                         ulonglong *number)
{
  Result_rows rows;
  *number= 0;
  if (exec(sql, error, &rows))
    return true;
  if (!rows.empty() && !rows[0].empty())
    *number= strtoull(rows[0][0].second.c_str(), NULL, 10);
  return false;
}


/** End the transaction and release its metadata locks */
bool Daemon::end_transaction(bool commit, Sql_error *error)
{
  bool res= false;
  absorb_kill();
  if (commit)
  {
    res= trans_commit_stmt(thd) || trans_commit(thd);
    if (res && error)
    {
      error->code= thd->is_error() ? thd->get_stmt_da()->sql_errno() :
                                     ER_ERROR_DURING_COMMIT;
      error->message= thd->is_error() ? thd->get_stmt_da()->message() :
                                        "commit failed";
    }
  }
  if (!commit || res)
  {
    trans_rollback_stmt(thd);
    trans_rollback(thd);
  }
  thd->clear_error();
  thd->release_transactional_locks();
  return res;
}


/**
  Execute a SELECT and insert its rows with INSERT ... VALUES.

  A plain SELECT reads the snapshot of the transaction, the SELECT of an
  INSERT ... SELECT reads the newest rows. Every value travels as the
  hexadecimal form of its bytes, so nothing is converted or escaped.

  @param columns  the number of columns of the query
  @param insert   "INSERT INTO t (c, ...) VALUES "
*/
bool Daemon::copy_rows(const std::string &select, size_t columns,
                       const std::string &insert, Sql_error *error)
{
  std::string names, values;
  for (size_t i= 0; i < columns; i++)
  {
    const std::string name= "`mvc" + std::to_string(i) + "`";
    names+= (i ? ", " : "") + name;
    values+= (i ? ", HEX(CAST(" : "HEX(CAST(") + name + " AS BINARY))";
  }
  Result_rows rows;
  if (exec("WITH `mvx` (" + names + ") AS (" + select + ") SELECT " + values +
           " FROM `mvx`", error, &rows))
    return true;

  std::string sql;
  size_t pending= 0;
  for (const Result_row &row : rows)
  {
    sql+= pending ? ",(" : insert + "(";
    for (size_t i= 0; i < row.size(); i++)
      sql+= (i ? "," : "") +
            (row[i].first ? "NULL" : "_binary X'" + row[i].second + "'");
    sql+= ")";
    if (++pending == sv_in_list_chunk_size)
    {
      if (exec(sql, error))
        return true;
      sql.clear();
      pending= 0;
    }
  }
  return pending && exec(sql, error);
}

/* ------------------------------------------------------------------ */
/* State file                                                          */
/* ------------------------------------------------------------------ */

/*
  datadir/mview_refresh.state, text:

    mview_refresh 1
    binlog <hex file name> <position> <time when the file was made>
    refresh_all <0|1>
    clean <1 after an orderly shutdown>
    view <stale 0|1> <epoch> <signature> <hex schema> <hex name>
    ...
    end

  The position is a transaction boundary; the views that are listed and not
  stale have everything before it. Other views are adopted when they are seen.
*/

static std::string state_path()
{
  return std::string(mysql_real_data_home) + "mview_refresh.state";
}


void Daemon::load_state()
{
  FILE *in= fopen(state_path().c_str(), "r");
  if (!in)
  {
    if (errno != ENOENT)
      log_message(LOG_ERR, "cannot read " + state_path() + ": " +
                           strerror(errno));
    return;
  }
  char line[2048], a[1024], b[1024];
  ulonglong n1, n2;
  int flag;
  bool header= false, complete= false;
  while (fgets(line, sizeof(line), in))
  {
    std::string db, name;
    if (!header)
    {
      if (!(header= !strncmp(line, "mview_refresh 1\n", 16)))
        break;
    }
    else if (sscanf(line, "binlog %1023s %llu %llu", a, &n1, &n2) == 3)
    {
      have_saved= !from_hex(a, &saved.file) && !saved.file.empty();
      saved.pos= n1;
      saved_created= (time_t) n2;
    }
    else if (sscanf(line, "refresh_all %d", &flag) == 1)
      refresh_all_pending= flag;
    else if (sscanf(line, "clean %d", &flag) == 1)
      clean_start= flag;
    else if (sscanf(line, "view %d %llu %llu %1023s %1023s", &flag, &n1, &n2,
                    a, b) == 5)
    {
      if (!from_hex(a, &db) && !from_hex(b, &name))
      {
        Known_view &view= known[{db, name}];
        view.stale= flag;
        view.epoch= n1;
        view.signature= n2;
      }
    }
    else if (!strcmp(line, "end\n"))
      complete= true;
  }
  fclose(in);
  if (!complete || !have_saved)
  {
    log_message(LOG_ERR, state_path() + " is damaged and ignored");
    have_saved= false;
    known.clear();
    refresh_all_pending= true;
  }
  publish_stale();
}


/** The file is replaced with a rename: after a crash it is the old one */
void Daemon::save_state(bool clean)
{
  last_save= Clock::now();
  if (!have_saved)
    return;
  /* The views must not lose changes that are before the saved position */
  ha_flush_logs();
  std::string text= "mview_refresh 1\nbinlog " + to_hex(saved.file) + " " +
                    std::to_string(saved.pos) + " " +
                    std::to_string((ulonglong) saved_created) +
                    "\nrefresh_all " + (refresh_all_pending ? "1" : "0") +
                    "\nclean " + (clean ? "1" : "0") + "\n";
  for (const auto &entry : known)
    text+= "view " + std::to_string((int) entry.second.stale) + " " +
           std::to_string(entry.second.epoch) + " " +
           std::to_string(entry.second.signature) + " " +
           to_hex(entry.first.first) + " " + to_hex(entry.first.second) + "\n";
  text+= "end\n";

  const std::string path= state_path(), tmp= path + ".tmp";
  File out= my_open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, MYF(0));
  bool failed= out < 0;
  if (!failed)
  {
    failed= my_write(out, (const uchar*) text.data(), text.size(),
                     MYF(MY_NABP)) || my_sync(out, MYF(0));
    failed|= my_close(out, MYF(0)) != 0;
  }
  if (failed || my_rename(tmp.c_str(), path.c_str(), MYF(0)) ||
      my_sync_dir_by_file(path.c_str(), MYF(0)))
  {
    log_limited(LOG_ERR, "state", "cannot write " + path + ": " +
                                  strerror(my_errno));
    state_dirty= true;
    return;
  }
  state_dirty= false;
}


/**
  Show the saved position in the status. Only when the views have everything
  before it: not when views still have to be refreshed.
*/
void Daemon::publish_applied()
{
  {
    std::lock_guard<std::mutex> guard(status.mutex);
    status.applied_file= saved.file;
  }
  status.applied_pos= saved.pos;
  status.reset_count= reset_count;
  mview_set_applied_position(saved.file, saved.pos, reset_count);
}


/** Tell the server which views are current, for the rewrite of queries */
void Daemon::publish_maintained()
{
  std::vector<Mview_maintained> list;
  if (serving)
  {
    /* Others see the steps of a change of a view that is not transactional */
    for (const View &view : views)
    {
      if (!view.maintained || view.needs_refresh || !view.transactional)
        continue;
      list.push_back({view.def.db, view.def.name, view.def.epoch});
      for (const View *member : view.tree)
        if (member != &view)
          list.push_back({member->def.db, member->def.name,
                          member->def.epoch});
    }
  }
  mview_set_maintained(std::move(list));
}


void Daemon::set_serving(bool on)
{
  if (on == serving)
    return;
  serving= on;
  serving_since= my_time(0);
  publish_maintained();
}


void Daemon::publish_stale()
{
  std::string list;
  ulonglong count= 0;
  for (const auto &entry : known)
  {
    if (!entry.second.stale)
      continue;
    count++;
    list+= (list.empty() ? "" : ",") + entry.first.first + "." +
           entry.first.second;
  }
  status.stale_views= count;
  {
    std::lock_guard<std::mutex> guard(status.mutex);
    status.stale_list= list;
  }
  publish_maintained();
}

/* ------------------------------------------------------------------ */
/* Views                                                               */
/* ------------------------------------------------------------------ */

/** Errors that go away by themselves */
static bool is_transient(uint code)
{
  switch (code) {
  case ER_LOCK_WAIT_TIMEOUT:
  case ER_LOCK_DEADLOCK:
  case ER_CHECKREAD:
  case ER_QUERY_INTERRUPTED:
  case ER_CONNECTION_KILLED:
  case ER_STATEMENT_TIMEOUT:
  case ER_CANT_UPDATE_WITH_READLOCK:
  case ER_OPTION_PREVENTS_STATEMENT:            // read_only
  case ER_TABLE_DEF_CHANGED:
  case ER_NEED_REPREPARE:
  case ER_SERVER_SHUTDOWN:
    return true;
  default:
    return false;
  }
}


/** Changes when the view is made again with another definition */
static ulonglong view_signature(const Mview_def &def)
{
  ulonglong hash= 14695981039346656037ULL;
  for (const std::string &part : {def.definition, def.engine, def.from_sql,
                                  def.where_sql, def.detail_columns})
    hash= hash_string(part, hash);
  for (const Mview_table &table : def.tables)
    for (const String_vector *names : {&table.pk_columns, &table.key_columns,
                                       &table.ref_columns})
      for (const std::string &name : *names)
        hash= hash_string(name, hash);
  for (const Mview_agg_state &state : def.states)
    hash= hash_string(state.full_sql, hash);
  return hash;
}


void Daemon::drop_tmp_tables(View *view)
{
  if (view->tmp_ready)
  {
    for (const std::string &table : view->all_tmp_tables())
      exec("DROP TEMPORARY TABLE IF EXISTS " + table, NULL);
  }
  view->tmp_ready= false;
}


/**
  Stop to maintain a view until the user refreshes it.
  @param new_epoch  the daemon itself has just refreshed it
*/
void Daemon::mark_stale(View *view, const std::string &reason, bool new_epoch)
{
  Known_view &entry= known[view->key];
  const bool is_new= !entry.stale || entry.epoch != view->def.epoch;
  entry= {new_epoch ? 0 : view->def.epoch, view->signature, true};
  view->maintained= view->needs_refresh= false;
  if (new_epoch)
    views_loaded= false;                        // look at the epoch now
  if (is_new)
  {
    log_message(LOG_ERR, "materialized view " + view->name + " is STALE and "
                "not maintained any more: " + reason + ". Run REFRESH "
                "MATERIALIZED VIEW to make it current.");
    state_dirty= true;
  }
  publish_stale();
}


void Daemon::mark_in_sync(View *view)
{
  known[view->key]= {view->def.epoch, view->signature, false};
  view->maintained= true;
  view->needs_refresh= false;
  state_dirty= true;
  publish_stale();
}


/** Read the row events of a table, at least these columns */
void Daemon::track(const Mview_table_name &name,
                   const std::set<unsigned> &columns)
{
  Tracked_table &table= tracked[name];
  table.base= &base_tables.at(name);
  std::set<unsigned> all(table.columns.begin(), table.columns.end());
  all.insert(columns.begin(), columns.end());
  if (all.empty())
    all.insert(0);              // SELECT COUNT(*) FROM t: only the rows count
  table.columns.assign(all.begin(), all.end());
}


/**
  Prepare a view that is maintained: the names of its temporary tables, ...
  @return why it cannot be maintained; empty if it can
*/
std::string Daemon::setup_view(View *view)
{
  const Mview_def &def= view->def;
  const size_t i= view - &views[0];
  for (const Mview_table &table : def.tables)
    if (binlog_filter->is_on() && !table.hidden &&
        !binlog_filter->db_ok(table.db.c_str()))
      return "the changes of schema " + table.db + " are not written to the "
             "binary log (binlog_do_db, binlog_ignore_db)";

  /* Names for the temporary tables */
  auto tmp_name= [&](const char *kind, size_t n)
  {
    return qualified(def.db, "mview_refresh_" + std::string(kind) +
                             std::to_string(i) + "_" + std::to_string(n));
  };
  if (!def.owner.empty())
    view->changed_rows= tmp_name("h", 0);
  if (def.is_aggregate || view->join_where())
    for (size_t t= 0; t < def.tables.size(); t++)
      view->delta.push_back(tmp_name("d", t));
  if (def.is_aggregate)
  {
    view->state_table= qualified(def.db, def.state_name);
    if (def.delta_capable)
    {
      view->gd= tmp_name("gd", 0);
      view->gs= tmp_name("gs", 0);
      view->nv= tmp_name("nv", 0);
    }
    if (!def.group_exprs.empty())
      view->rg= tmp_name("rg", 0);
    view->snapshot_class= !strcasecmp(def.engine.c_str(), "InnoDB");
    for (const Mview_table &table : def.tables)
      view->snapshot_class&=
        !strcasecmp(base_tables.at({table.db, table.table}).engine.c_str(),
                    "InnoDB");
  }
  else
  {
    view->key_table= tmp_name("k", 0);
    for (size_t k= 0; k < def.tables[def.root].pk_columns.size(); k++)
      view->key_cols.push_back(quote("mvk" + std::to_string(k)));
  }
  return "";
}


/**
  Find the hidden views of a view.
  @param[out] torn  a statement that changes the tree was interrupted by a
                    crash: the views must be refreshed
  @param[out] missing  a hidden view does not exist
  @return why the view cannot be maintained; empty if it can
*/
std::string Daemon::link_tree(View *root, bool *torn, bool *missing)
{
  for (const std::string &name : root->def.hidden_views)
  {
    auto it= views_by_name.find({root->def.db, name});
    if (it == views_by_name.end())
    {
      *missing= true;
      return "the table " + name + " of one of its common table expressions "
             "or derived tables does not exist";
    }
    View *hidden= it->second;
    root->tree.push_back(hidden);
    root->signature= hash_string(std::to_string(hidden->signature),
                                 root->signature);
    root->transactional&= hidden->transactional;
    *torn|= hidden->def.epoch != root->def.epoch || hidden->def.unfilled ||
            hidden->def.refresh_mode != root->def.refresh_mode;
    /*
      The definitions of MANUAL views are loaded without the columns of the
      base tables.
    */
    if (hidden->def.refresh_mode != root->def.refresh_mode)
      return "ALTER MATERIALIZED VIEW was interrupted";
  }
  root->tree.push_back(root);
  return "";
}


/**
  Load the materialized views and decide which ones are maintained.

  Does a view have every change that the reader is past?

  CREATE and REFRESH MATERIALIZED VIEW hold read-only locks on the base
  tables from before they fill the view until after they have changed
  mview_registry_version, and the reader looks at the version after it has
  read the first event of every transaction (read_batch()). So when a view
  appears or is filled again, the changes that were read before are in it, and
  the later ones are read with the view known: no refresh is needed.

  A refresh is needed ("adopt") for a view that this daemon saw as MANUAL, as
  ALTER does not fill it, and for a view that is not in the state file when
  the daemon starts.

  @retval true  they cannot be loaded now; try again
*/
bool Daemon::load_views()
{
  absorb_kill();
  /* Read first: a change during the load is a new version later */
  const uint64_t version= mview_registry_version;
  std::vector<Mview_def> defs;
  Mview_base_tables tables;

  thd->reset_for_next_command();
  thd->set_query_id(next_query_id());
  thd->set_time();
  const bool failed= mview_load_all(thd, &defs, &tables);
  Sql_error load_error;
  if (failed && thd->is_error())
  {
    load_error.code= thd->get_stmt_da()->sql_errno();
    load_error.message= thd->get_stmt_da()->message();
  }
  end_transaction(false);
  thd->cleanup_after_query();
  free_root(thd->mem_root, MYF(MY_KEEP_PREALLOC));
  if (failed)
  {
    if (!should_stop())
      log_limited(LOG_WARN, "load", "cannot load the materialized views, "
                  "trying again: " + load_error.print());
    return true;
  }

  for (View &view : views)
    drop_tmp_tables(&view);
  end_transaction(true);
  load_index_files();
  views_loaded= false;                          // until the end
  previous_views.clear();
  for (const View &view : views)
    previous_views[view.key]=
      view.def.refresh_mode == Mview_refresh_mode::SYNCHRONOUS &&
      !view.needs_refresh;
  /* Rows that were decoded with other columns: see Changes::merge() */
  views_by_name.clear();
  views.clear();
  tracked.clear();
  table_maps.clear();
  base_tables= std::move(tables);
  views.resize(defs.size());

  std::set<Mview_table_name> seen;
  ulonglong count= 0;
  for (size_t i= 0; i < defs.size(); i++)
  {
    View &view= views[i];
    view.def= std::move(defs[i]);
    view.key= {view.def.db, view.def.name};
    view.name= qualified(view.key);
    view.transactional= view.def.transactional;
    view.signature= view_signature(view.def);
    views_by_name[view.key]= &view;
  }
  for (View &view : views)
  {
    const Mview_def &def= view.def;
    if (!def.owner.empty())
      continue;                                 // see its owner
    seen.insert(view.key);
    if (def.refresh_mode != Mview_refresh_mode::SYNCHRONOUS)
    {
      known.erase(view.key);                    // adopted if that changes
      continue;
    }

    std::string problem;
    bool torn_tree= false, missing= false;
    if (!def.hidden_views.empty())
      problem= link_tree(&view, &torn_tree, &missing);
    if (missing && !hidden_view_missing)
    {
      /* DROP MATERIALIZED VIEW is probably on its way: look again */
      hidden_view_missing= true;
      return true;
    }
    std::vector<View*> members= view.tree;
    if (members.empty())
      members.push_back(&view);
    for (View *member : members)
      if (problem.empty())
        problem= member->def.problem.empty() ? setup_view(member) :
                                               member->def.problem;
    if (!problem.empty())
    {
      mark_stale(&view, problem);
      continue;
    }

    bool adopt;
    auto entry= known.find(view.key);
    if (entry == known.end())
    {
      auto before= previous_views.find(view.key);
      adopt= !ever_loaded ||
             (before != previous_views.end() && !before->second);
    }
    else
    {
      if (entry->second.stale && !entry->second.epoch)
        entry->second.epoch= def.epoch;
      if (entry->second.stale && entry->second.epoch == def.epoch &&
          entry->second.signature == view.signature)
        continue;                               // until the user refreshes it
      /* Followed without a gap, or filled again */
      adopt= false;
    }
    adopt|= refresh_all_pending || def.unfilled || torn_tree ||
            (!view.transactional && !ever_loaded && !clean_start);
    const bool forced= refresh_all_pending || def.unfilled || torn_tree ||
                       (!view.transactional && !clean_start);

    bool all_ahead= true, any_aggregate= false, unusable= false;
    for (View *member : members)
    {
      if (!member->def.is_aggregate)
        continue;
      /*
        An aggregate view says itself up to where it is exact. It needs a
        refresh if that is unknown, or if the reader is past it and did not
        collect its rows on the way.
      */
      Sql_error error;
      const bool failed= read_view_position(member, false, &error);
      end_transaction(!failed);
      if (failed)
      {
        if (is_transient(error.code) || should_stop() ||
            mview_registry_version != version)
          return true;
        problem= "its state table cannot be read: " + error.print();
        break;
      }
      any_aggregate= true;
      unusable|= !position_usable(*member);
      all_ahead&= file >= 0 && !is_after(reader_position(), member->pos);
    }
    if (!problem.empty())
    {
      mark_stale(&view, problem);
      continue;
    }
    if (unusable)
      adopt= true;
    else if (adopt && !forced && any_aggregate && all_ahead)
      adopt= false;
    if (adopt)
    {
      known.erase(view.key);    // not in the state file until it is refreshed
      view.needs_refresh= true;
    }
    else
      mark_in_sync(&view);
    count++;

    for (const View *member : members)
    for (const Mview_table &table : member->def.tables)
    {
      const Mview_table_name name(table.db, table.table);
      std::set<unsigned> columns(table.pk_ordinals.begin(),
                                 table.pk_ordinals.end());
      if (!member->delta.empty())
        columns.insert(table.ref_ordinals.begin(), table.ref_ordinals.end());
      track(name, columns);
      tracked[name].is_base= true;

      /* The tables whose changes cascade to it, directly or not */
      std::set<Mview_table_name> visited;
      std::vector<Mview_table_name> queue(1, name);
      while (!queue.empty())
      {
        const Mview_table_name child= queue.back();
        queue.pop_back();
        auto base= base_tables.find(child);
        if (base == base_tables.end() || !visited.insert(child).second)
          continue;
        for (const Mview_cascade &cascade : base->second.cascades)
        {
          auto parent= base_tables.find(cascade.parent);
          if (parent == base_tables.end())
            continue;
          Tracked_table::Child link= {name, cascade.on_update,
                                      cascade.on_delete, {}};
          const String_vector &all= parent->second.columns;
          for (const std::string &column : cascade.parent_columns)
            for (size_t c= 0; c < all.size(); c++)
              if (Lex_ident_column(all[c].data(), all[c].size()).
                    streq(LEX_CSTRING{column.data(), column.size()}))
                link.columns.push_back((unsigned) c);
          track(cascade.parent, {link.columns.begin(), link.columns.end()});
          tracked[cascade.parent].children.push_back(link);
          queue.push_back(cascade.parent);
        }
      }
    }
  }

  /* Rows that were read and not applied must have the columns wanted now */
  for (auto it= batch.changes.tables.begin();
       it != batch.changes.tables.end();)
  {
    const Mview_table_name name= it->first;
    auto table= tracked.find(name);
    const bool usable= table != tracked.end() &&
                       table->second.columns == it->second.columns;
    ++it;
    if (!usable)
      batch.changes.refresh_table(name, change_end());
  }
  for (auto it= known.begin(); it != known.end();)
    it= seen.count(it->first) ? std::next(it) : known.erase(it);
  publish_stale();
  status.views= count;
  registry_version= version;
  views_loaded= ever_loaded= true;
  hidden_view_missing= false;
  if (refresh_all_pending)
  {
    /* The views are not in the state file until they are refreshed */
    refresh_all_pending= false;
    save_state();
  }
  return false;
}

/* ------------------------------------------------------------------ */
/* Reader                                                              */
/* ------------------------------------------------------------------ */

/**
  Is this server a replica that does not write the changes of its primary to
  its own binary log
*/
static bool is_unlogged_replica()
{
  bool res= false;
  if (opt_log_slave_updates)
    return false;
  mysql_mutex_lock(&LOCK_active_mi);
  if (master_info_index)
  {
    HASH *hash= &master_info_index->master_info_hash;
    for (ulong i= 0; i < hash->records && !res; i++)
      res= ((Master_info*) my_hash_element(hash, i))->host[0] != 0;
  }
  mysql_mutex_unlock(&LOCK_active_mi);
  return res;
}


/** @retval true  the views cannot be maintained now */
bool Daemon::check_requirements()
{
  std::string problem;
  if (const char *text= mview_binlog_problem())
    problem= text;
  else if (is_unlogged_replica())
    problem= "this server is a replica without --log-slave-updates: the "
             "changes of the primary are not in its binary log";
  if (problem.empty())
  {
    if (!problem_logged.empty())
      log_message(LOG_NOTE, "maintaining materialized views again");
    problem_logged.clear();
    return false;
  }
  set_state(("disabled: " + problem).c_str());
  if (problem != problem_logged)
    log_message(LOG_WARN, "SYNCHRONOUS materialized views are not "
                "maintained: " + problem);
  problem_logged= problem;
  if (!refresh_all_pending)
  {
    /* There will be changes that are not in the binary log as rows */
    refresh_all_pending= true;
    discard_transaction();
    clear_batch();
    views_loaded= false;
    if (have_saved)
      save_state();
  }
  return true;
}


void Daemon::close_reader()
{
  if (file >= 0)
  {
    end_io_cache(&cache);
    mysql_file_close(file, MYF(0));
    file= -1;
  }
  delete fdev;
  fdev= NULL;
  thd->reset_current_linfo();
}


/**
  Open a binary log file to read from a position, which is a transaction
  boundary or anything before the first event.
*/
bool Daemon::open_reader(const std::string &name, my_off_t pos,
                         std::string *why)
{
  const char *errmsg= NULL;
  int error;
  close_reader();
  discard_transaction();
  prepared.clear();
  reset_count= mysql_bin_log.get_reset_master_count();
  limit= 0;
  /* The index has the names with the directory of the binary log */
  char path[FN_REFLEN];
  mysql_bin_log.make_log_name(path, file_name(name.c_str()).c_str());
  if (mysql_bin_log.find_log_pos(&linfo, path, true))
  {
    *why= "binary log file " + name + " does not exist any more";
    return true;
  }
  /* From here on the file is not purged */
  thd->set_current_linfo(&linfo);
  if ((file= open_binlog(&cache, linfo.log_file_name, &errmsg)) < 0)
  {
    *why= "cannot open " + std::string(linfo.log_file_name) + ": " +
          (errmsg ? errmsg : "unknown error");
    return true;
  }

  Format_description_log_event start(4);
  Log_event *ev= Log_event::read_log_event(&cache, &error, &start, true,
                                           false, UINT_MAX32);
  if (!ev || ev->get_type_code() != FORMAT_DESCRIPTION_EVENT)
  {
    delete ev;
    *why= std::string(linfo.log_file_name) + " has no format description";
    return true;
  }
  fdev= (Format_description_log_event*) ev;
  file_created= fdev->when;
  my_off_t first= my_b_tell(&cache);
  /* The key of an encrypted file is in the event after it */
  if (first < my_b_filelength(&cache) &&
      (ev= Log_event::read_log_event(&cache, &error, fdev, true, false,
                                     UINT_MAX32)))
  {
    const bool is_key= ev->get_type_code() == START_ENCRYPTION_EVENT;
    const bool failed= is_key &&
      fdev->start_decryption((Start_encryption_log_event*) ev);
    delete ev;
    if (failed)
    {
      *why= "cannot decrypt " + std::string(linfo.log_file_name);
      return true;
    }
    if (is_key)
      first= my_b_tell(&cache);
  }
  if (reinit_io_cache(&cache, READ_CACHE, MY_MAX(pos, first), 0, 1))
  {
    *why= "cannot read " + std::string(linfo.log_file_name);
    return true;
  }
  return false;
}


bool Daemon::next_file(std::string *why)
{
  if (mysql_bin_log.find_next_log(&linfo, true))
  {
    *why= "there is no binary log file after " +
          std::string(linfo.log_file_name);
    return true;
  }
  const bool was_in_trx= in_trx;
  auto keep= std::move(prepared);
  if (open_reader(linfo.log_file_name, 0, why))
    return true;
  prepared= std::move(keep);
  /* A transaction does not span files: the server crashed in it */
  if (was_in_trx)
    log_message(LOG_NOTE, "an incomplete transaction at the end of a binary "
                "log file was ignored");
  return false;
}


/** Continue at the current end of the binary log, and refresh all views */
void Daemon::forget_position()
{
  refresh_all_pending= true;
  set_serving(false);
  mview_set_applied_position("", 0, reset_count);
  have_saved= false;
  {
    std::lock_guard<std::mutex> guard(status.mutex);
    status.applied_file.clear();
  }
  status.applied_pos= 0;
  known.clear();
  views_loaded= false;
  close_reader();
  discard_transaction();
  clear_batch();
  deferred= false;
  read_failures= 0;
}


void Daemon::lost_position(const std::string &why)
{
  if (should_stop())
    return;
  log_message(LOG_WARN, "cannot continue at the position in the binary log: " +
              why + ". All SYNCHRONOUS materialized views are refreshed");
  forget_position();
}


bool Daemon::init_position()
{
  std::string why;
  if (have_saved)
  {
    const bool failed= open_reader(saved.file, saved.pos, &why);
    if (!failed && file_created == saved_created &&
        saved.pos <= my_b_filelength(&cache))
    {
      if (!clean_start)
        save_state();
      return false;
    }
    lost_position(!failed ? saved.file + " is another file now" : why);
  }
  LOG_INFO end;
  mysql_bin_log.get_current_log(&end);
  if (open_reader(end.log_file_name, end.pos, &why))
  {
    log_limited(LOG_ERR, "open", "cannot read the binary log: " + why);
    close_reader();
    return true;
  }
  saved= {file_name(end.log_file_name), end.pos};
  saved_created= file_created;
  have_saved= true;
  save_state();
  return false;
}


void Daemon::wait_for_binlog(ulong milliseconds)
{
  char name[FN_REFLEN];
  PSI_stage_info old_stage;
  struct timespec until;
  set_timespec_nsec(until, milliseconds * 1000000ULL);
  mysql_mutex_t *mutex= mysql_bin_log.get_binlog_end_pos_lock();
  mysql_mutex_lock(mutex);
  const my_off_t end= mysql_bin_log.get_binlog_end_pos(name);
  if (should_stop() || strcmp(name, linfo.log_file_name) ||
      end > my_b_tell(&cache))
  {
    mysql_mutex_unlock(mutex);
    return;
  }
  thd->ENTER_COND(mysql_bin_log.get_bin_log_cond(), mutex, &stage_waiting,
                  &old_stage);
  if (!thd->killed)
    mysql_bin_log.wait_for_update_binlog_end_pos(thd, &until);
  thd->EXIT_COND(&stage_running);
}


void Daemon::discard_transaction()
{
  in_trx= false;
  trx= Changes();
  trx_xid.clear();
  table_maps.clear();
  fragments.clear();
  next_fragment= 0;
}


void Daemon::clear_batch()
{
  batch= Batch();
  refreshed.clear();
  /* It counts the transactions of the batch */
  for (View &view : views)
    view.applied_trx= 0;
}


void Daemon::add_transaction(Changes *changes, time_t when)
{
  if (changes->empty())
    return;
  batch.reload|= changes->reload;
  batch.close|= changes->reload;
  batch.changes.merge(changes, (unsigned) batch.trx_ends.size(),
                      change_end());
  batch.trx_ends.push_back(reader_position());
  batch.transactions++;
  if (when)
    status.last_read= when;
  if (batch.changes.bytes > sv_transaction_memory)
  {
    log_message(LOG_NOTE, "the changed rows need more memory than "
                "mview_refresh_transaction_memory: the materialized views of "
                "the tables are refreshed instead");
    batch.changes.drop_rows(change_end());
  }
}


void Daemon::commit_transaction(time_t when)
{
  add_transaction(&trx, when);
  discard_transaction();
}


/** The rows of the tables whose rows depend on those of this one changed */
void Daemon::refresh_children(const Tracked_table &table, Changes *to)
{
  for (const Tracked_table::Child &child : table.children)
    to->refresh_table(child.table);
}


void Daemon::process_table_map(Table_map_log_event *ev)
{
  const Mview_table_name name(ev->get_db_name(), ev->get_table_name());
  auto table= tracked.find(name);
  if (table == tracked.end())
  {
    table_maps.erase(ev->get_table_id());
    return;
  }
  Table_map map;
  map.name= name;
  map.def.reset(ev->create_table_def());
  map.usable= same_columns(*map.def, *table->second.base);
  table_maps[ev->get_table_id()]= std::move(map);
}


void Daemon::process_rows(Rows_log_event *ev)
{
  auto map= table_maps.find(ev->get_table_id());
  if (map == table_maps.end())
    return;
  const Mview_table_name &name= map->second.name;
  const Tracked_table &table= tracked.at(name);
  const bool skip= !table.is_base || trx.refresh_tables.count(name);
  if (skip && table.children.empty())
    return;

  std::string why;
  std::vector<Row_change> rows;
  if (!map->second.usable)
    why= "the event is of a table with other columns";
  if (!why.empty() || decode_rows(*map->second.def, *table.base, ev,
                                  table.columns, &rows, &why))
  {
    log_limited(LOG_WARN, "decode" + qualified(name),
                "changed rows of " + qualified(name) + " cannot be used (" +
                why + "); its materialized views are refreshed");
    trx.refresh_table(name);
    refresh_children(table, &trx);
    return;
  }

  for (const Tracked_table::Child &child : table.children)
  {
    /* Does one of the rows make the foreign key change other rows */
    bool cascades= false;
    for (const Row_change &row : rows)
    {
      if (!row.has_old())
        continue;
      if (!row.has_new())
        cascades|= child.on_delete;
      else if (child.on_update)
      {
        for (unsigned column : child.columns)
        {
          const size_t slot= std::lower_bound(table.columns.begin(),
                                              table.columns.end(), column) -
                             table.columns.begin();
          const Cell &before= row.before[slot], &after= row.after[slot];
          cascades|= before.state != after.state ||
                     before.state == Cell_state::UNSUPPORTED ||
                     before.literal != after.literal;
        }
      }
      if (cascades)
        break;
    }
    if (cascades)
      trx.refresh_table(child.table);
  }
  if (skip || trx.refresh_tables.count(name))
    return;

  Table_changes &changes= trx.tables[name];
  changes.columns= table.columns;
  for (Row_change &row : rows)
  {
    trx.bytes+= row.bytes();
    changes.rows.push_back(std::move(row));
  }
  trx.rows+= rows.size();
  if (trx.bytes > sv_transaction_memory)
  {
    log_message(LOG_NOTE, "a transaction changed more rows than fit in "
                "mview_refresh_transaction_memory: the materialized views of "
                "its tables are refreshed instead");
    trx.drop_rows();
  }
}


/** A part of a row event that was too big for one event */
void Daemon::process_fragment(const Partial_rows_log_event *ev)
{
  if (ev->seq_no == 1)
  {
    fragments.clear();
    next_fragment= 1;
  }
  if (!next_fragment || ev->seq_no != next_fragment)
  {
    log_message(LOG_WARN, "a fragment of a row event is missing in the binary "
                "log; all materialized views are refreshed");
    trx.refresh_everything();
    next_fragment= 0;
    return;
  }
  fragments.append((const char*) ev->ev_buffer_base + ev->start_offset,
                   ev->end_offset - ev->start_offset);
  if (next_fragment++ != ev->total_fragments)
    return;

  const char *error= NULL;
  Log_event *rows= NULL;
  uchar *buffer= (uchar*) my_malloc(PSI_NOT_INSTRUMENTED, fragments.size(),
                                    MYF(MY_WME));
  if (buffer)
  {
    memcpy(buffer, fragments.data(), fragments.size());
    rows= Log_event::read_log_event_no_checksum(buffer, fragments.size(),
                                                &error, fdev);
  }
  std::string().swap(fragments);
  next_fragment= 0;
  if (rows)
  {
    rows->register_temp_buf(buffer, true);
    process_event(rows);
    delete rows;
    return;
  }
  my_free(buffer);
  log_message(LOG_WARN, "a fragmented row event cannot be read; all "
              "materialized views are refreshed");
  trx.refresh_everything();
}


void Daemon::process_query(const Query_log_event *ev)
{
  const char *query= ev->query;
  const size_t length= ev->q_len;
  if (!query || !length)
    return;
  const String_vector words= leading_words(query, length, 12);
  if (words.empty())
    return;
  const std::string &w0= words[0];
  const std::string w1= words.size() > 1 ? words[1] : std::string();

  /* Changes of tables without transactions stay when the others are undone */
  auto undo= [this]() { trx.drop_rows(); };

  if (w0 == "BEGIN" || w0 == "SAVEPOINT" || w0 == "RELEASE" ||
      (w0 == "START" && w1 == "TRANSACTION"))
    return;
  if (w0 == "COMMIT")
  {
    commit_transaction(ev->when);
    return;
  }
  if (w0 == "ROLLBACK")
  {
    undo();
    if (w1 != "TO")
      commit_transaction(ev->when);
    return;
  }
  if (w0 == "XA")
  {
    if (w1 != "COMMIT" && w1 != "ROLLBACK")
      return;
    auto entry= prepared.find(trx_xid);
    if (entry != prepared.end())
    {
      if (w1 == "COMMIT")
      {
        if (!entry->second.empty())
          batch.xa_commit= batch.has_xa= true;
        add_transaction(&entry->second, ev->when);
      }
      prepared.erase(entry);
    }
    else if (w1 == "COMMIT" && !tracked.empty())
    {
      log_message(LOG_WARN, "XA COMMIT of a transaction that was prepared "
                  "before the daemon read the binary log; all materialized "
                  "views are refreshed");
      batch.changes.refresh_everything();
      batch.xa_commit= batch.close= true;
    }
    discard_transaction();
    return;
  }

  /* Statements that change neither the rows nor the columns of a table */
  static const std::set<std::string> harmless=
    {"ANALYZE", "GRANT", "REVOKE", "FLUSH", "SET", "REFRESH", "OPTIMIZE",
     "REPAIR", "USE", "INSTALL", "UNINSTALL", "SHUTDOWN", "CHANGE"};
  if (harmless.count(w0))
    return;
  static const std::set<std::string> dml=
    {"INSERT", "UPDATE", "DELETE", "REPLACE", "LOAD", "SELECT", "CALL", "DO",
     "WITH", "EXECUTE"};
  const bool is_dml= dml.count(w0);
  bool drop_schema= false;
  if (w0 == "CREATE" || w0 == "ALTER" || w0 == "DROP" || w0 == "RENAME")
  {
    if (w1 == "TEMPORARY" || (w1 == "OR" && words.size() > 3 &&
                              words[3] == "TEMPORARY"))
      return;
    static const std::set<std::string> other=
      {"VIEW", "MATERIALIZED", "TRIGGER", "PROCEDURE", "FUNCTION", "EVENT",
       "USER", "ROLE", "SERVER", "TABLESPACE", "LOGFILE", "PACKAGE",
       "SEQUENCE"};
    for (size_t i= 1; i < words.size(); i++)
    {
      if (words[i] == "TABLE" || words[i] == "TABLES" || words[i] == "INDEX")
        break;
      if (words[i] == "DATABASE" || words[i] == "SCHEMA")
      {
        drop_schema= w0 == "DROP";
        break;
      }
      if (other.count(words[i]))
        return;
    }
  }

  const std::string db= ev->db ? std::string(ev->db, ev->db_len) :
                                 std::string();
  Changes &target= in_trx ? trx : batch.changes;
  bool found= false;
  for (const auto &entry : tracked)
  {
    size_t at= 0;
    if (!mentions_table(query, length, entry.first, db) &&
        !(drop_schema && find_word(query, length, entry.first.first, &at)))
      continue;
    found= true;
    /* In a transaction: the end of it, see Changes::merge() */
    target.refresh_table(entry.first, in_trx ? Position() : change_end());
    if (is_dml || w0 == "TRUNCATE")
      refresh_children(entry.second, &target);
  }
  if (is_dml && !found && !tracked.empty())
  {
    /*
      A statement in place of rows (binlog_format of a session): a trigger or
      a stored function of it may have changed any table. Not if the server
      wrote it, to empty a MEMORY table after a restart.
    */
    static const std::string generated= "generated by server";
    if (std::search(query, query + length, generated.begin(),
                    generated.end()) != query + length)
      return;
    found= true;
    target.refresh_everything();
  }
  if (!found)
    return;
  if (!is_dml)
    target.reload= true;        // the columns may have changed
  if (!in_trx)
  {
    batch.reload|= target.reload;
    batch.close= true;
  }
  log_message(LOG_NOTE, "a statement that changes a table of a materialized "
              "view was read from the binary log: " +
              std::string(query, MY_MIN(length, 200)));
}


void Daemon::process_event(Log_event *ev)
{
  switch (ev->get_type_code()) {
  case GTID_EVENT:
  {
    const Gtid_log_event *gtid= (const Gtid_log_event*) ev;
    discard_transaction();
    in_trx= !(gtid->flags2 & Gtid_log_event::FL_STANDALONE);
    trx_prepared= gtid->flags2 & Gtid_log_event::FL_PREPARED_XA;
    if (gtid->flags2 & (Gtid_log_event::FL_PREPARED_XA |
                        Gtid_log_event::FL_COMPLETED_XA))
      trx_xid= std::to_string(gtid->xid.formatID) + "," +
               std::to_string(gtid->xid.gtrid_length) + "," +
               std::string(gtid->xid.data, gtid->xid.gtrid_length +
                                           gtid->xid.bqual_length);
    break;
  }

  case TABLE_MAP_EVENT:
    process_table_map((Table_map_log_event*) ev);
    break;

  case WRITE_ROWS_EVENT_V1:
  case UPDATE_ROWS_EVENT_V1:
  case DELETE_ROWS_EVENT_V1:
  case WRITE_ROWS_EVENT:
  case UPDATE_ROWS_EVENT:
  case DELETE_ROWS_EVENT:
  case WRITE_ROWS_COMPRESSED_EVENT_V1:
  case UPDATE_ROWS_COMPRESSED_EVENT_V1:
  case DELETE_ROWS_COMPRESSED_EVENT_V1:
  case WRITE_ROWS_COMPRESSED_EVENT:
  case UPDATE_ROWS_COMPRESSED_EVENT:
  case DELETE_ROWS_COMPRESSED_EVENT:
    process_rows((Rows_log_event*) ev);
    break;

  case PARTIAL_ROW_DATA_EVENT:
    process_fragment((Partial_rows_log_event*) ev);
    break;

  case XID_EVENT:
    commit_transaction(ev->when);
    break;

  case XA_PREPARE_LOG_EVENT:
    if (trx_prepared)
      /* Applied when XA COMMIT is read. Also if it is empty: it is known */
      prepared[trx_xid]= std::move(trx);
    else
      commit_transaction(ev->when);             // XA COMMIT ... ONE PHASE
    discard_transaction();
    break;

  case QUERY_EVENT:
  case QUERY_COMPRESSED_EVENT:
  case EXECUTE_LOAD_QUERY_EVENT:
    process_query((Query_log_event*) ev);
    break;

  case INCIDENT_EVENT:
    if (!tracked.empty())
    {
      log_message(LOG_WARN, "the binary log has an incident event, changes "
                  "may be missing; all materialized views are refreshed");
      batch.changes.refresh_everything();
      batch.close= true;
    }
    break;

  default:
    /* Format description, rotate, GTID list, checkpoint, annotate, ... */
    break;
  }
}


/**
  Read complete transactions into the batch.

  BATCH   apply it now
  IDLE    there is nothing to apply
  FAILED  the binary log cannot be read here

  With a target (the base tables are locked) it reads exactly up to it.
*/
Daemon::Read Daemon::read_batch(std::string *why)
{
  const Read done= target_set ? Read::BATCH : Read::IDLE;
  for (;;)
  {
    if (should_stop())
      return Read::STOP;
    if (reset_count != mysql_bin_log.get_reset_master_count())
    {
      *why= "RESET MASTER was executed";
      return Read::FAILED;
    }
    const my_off_t pos= my_b_tell(&cache);
    const bool in_target_file=
      target_set && target.file == file_name(linfo.log_file_name);
    if (in_target_file && pos >= target.pos)
      return Read::BATCH;
    if (!target_set && !in_trx &&
        (!sv_enabled || mview_registry_version != registry_version))
      return batch.has_work() ? Read::BATCH : Read::IDLE;

    if (!limit || pos >= limit)
    {
      char active[FN_REFLEN];
      mysql_bin_log.lock_binlog_end_pos();
      my_off_t end= mysql_bin_log.get_binlog_end_pos(active);
      mysql_bin_log.unlock_binlog_end_pos();
      const bool is_active= !strcmp(active, linfo.log_file_name);
      if (!is_active)
        end= my_b_filelength(&cache);
      if (pos >= end)
      {
        if (!is_active)
        {
          if (in_target_file)
          {
            *why= "the binary log ends before the position that was noted";
            return Read::FAILED;
          }
          if (next_file(why))
            return Read::FAILED;
          continue;
        }
        if (target_set)
        {
          pause(1);                             // written, not yet readable
          continue;
        }
        if (batch.has_work())
          return Read::BATCH;
        status.caught_up= true;
        set_state("waiting for the binary log");
        wait_for_binlog(sv_idle_wait_timeout);
        return Read::IDLE;
      }
      status.caught_up= false;
      set_state("reading the binary log");
      mysql_bin_log.wait_for_engine_commits();
      limit= in_target_file ? MY_MIN(end, target.pos) : end;
      /* The buffer may end in the middle of what was written since */
      if (reinit_io_cache(&cache, READ_CACHE, pos, 0, 1))
      {
        *why= "cannot read " + std::string(linfo.log_file_name);
        return Read::FAILED;
      }
    }

    int error= 0;
    Log_event *ev= Log_event::read_log_event(&cache, &error, fdev, true, false,
                                             UINT_MAX32);
    thd->clear_error();
    if (!ev)
    {
      *why= "error " + std::to_string(error) + " reading " +
            linfo.log_file_name + " at " + std::to_string(pos);
      return Read::FAILED;
    }
    if (!in_trx && mview_registry_version != registry_version)
    {
      /*
        This may be the first event of a transaction that changes the tables
        of a new view: read it again when the views are loaded.
      */
      delete ev;
      limit= 0;
      if (reinit_io_cache(&cache, READ_CACHE, pos, 0, 1))
      {
        *why= "cannot read " + std::string(linfo.log_file_name);
        return Read::FAILED;
      }
      return batch.has_work() ? Read::BATCH : done;
    }
    process_event(ev);
    delete ev;
    read_failures= 0;

    if (in_trx)
      continue;
    batch.end= reader_position();
    batch.has_end= true;
    status.read_pos= batch.end.pos;
    {
      std::lock_guard<std::mutex> guard(status.mutex);
      if (status.read_file != batch.end.file)
        status.read_file= batch.end.file;
    }
    if (!target_set && (batch.close || batch.changes.rows >= sv_batch_rows ||
                        batch.transactions >= sv_batch_transactions ||
                        batch.changes.bytes >= sv_transaction_memory / 4))
      return Read::BATCH;
  }
}

/* ------------------------------------------------------------------ */
/* Applying: common parts                                              */
/* ------------------------------------------------------------------ */

/**
  After a failed attempt: roll back and decide what is next. Result::OK is to
  try again, or to give up if *give_up is set. Result::REPIN: the locks on the
  base tables are released.
*/
Result Daemon::after_error(const Sql_error &error, uint *attempt,
                           bool *give_up, const char *what, const View &view)
{
  *give_up= false;
  status.apply_errors++;
  end_transaction(false);
  if (should_stop())
    return Result::STOP;

  const bool transient= is_transient(error.code);
  (*attempt)++;
  if (*attempt == 1 || !transient)
    log_limited(LOG_WARN, view.name + what + std::to_string(error.code),
                std::string(what) + " of materialized view " + view.name +
                " failed: " + error.print() + "; statement: " +
                last_failed_sql);
  if (!transient && mview_registry_version != registry_version)
    return Result::RESTART;                     // the view was dropped, ...
  if (!transient && *attempt >= sv_retry_limit)
  {
    *give_up= true;
    return Result::OK;
  }
  /*
    Not with the base tables locked: who has the lock that we need may wait for
    them, a REFRESH of the user for example. We would be the victim every time.
  */
  const bool repin= transient && !pin_tickets.empty();
  if (repin)
    release_pin();
  pause(transient ? MY_MIN(100UL * *attempt, 5000UL) : 100UL);
  if (should_stop())
    return Result::STOP;
  if (repin)
    return sv_enabled ? Result::REPIN : Result::RESTART;
  return sv_enabled ? Result::OK : Result::RESTART;
}


Result Daemon::refresh_view(View *view, const std::string &reason)
{
  log_message(LOG_NOTE, "refreshing materialized view " + view->name + ": " +
              reason);
  /*
    REFRESH locks the base tables itself, and may have to wait for writers
    that wait for the locks of the daemon.
  */
  const bool was_pinned= !pin_tickets.empty();
  release_pin();
  known.erase(view->key);       // refreshed again if we stop in the middle
  view->needs_refresh= true;
  uint attempt= 0;
  for (;;)
  {
    Sql_error error;
    if (!exec("REFRESH MATERIALIZED VIEW " + view->name, &error) &&
        !end_transaction(true, &error))
    {
      status.full_refreshes++;
      torn= false;
      std::vector<View*> members= view->tree;
      if (members.empty())
        members.push_back(view);
      load_index_files();
      for (View *member : members)
      {
        member->force_pin= false;
        member->applied_trx= (unsigned) batch.trx_ends.size();
        if (!member->def.is_aggregate)
          continue;
        const bool failed= read_view_position(member, false, &error);
        end_transaction(!failed);
        if (failed || !position_usable(*member))
        {
          mark_stale(view, "REFRESH did not record a position that is in the "
                     "binary log", true);
          return Result::FAILED;
        }
      }
      mark_in_sync(view);
      refreshed[view->key]= batch.changes.requests;
      return was_pinned ? Result::REPIN : Result::OK;
    }
    bool give_up;
    const Result next= after_error(error, &attempt, &give_up, "REFRESH", *view);
    if (next != Result::OK)
      return next;
    if (give_up)
    {
      torn= false;
      /* It may have failed after it changed the epoch */
      mark_stale(view, "REFRESH MATERIALIZED VIEW failed: " + error.print(),
                 true);
      return Result::FAILED;
    }
  }
}


/** Replace the tables in the FROM clause of a view */
static std::string from_clause(const Mview_def &def,
                               const String_vector &sources)
{
  std::string out= def.from_template;
  for (size_t t= 0; t < sources.size(); t++)
  {
    const std::string token= "`mv$source$" + std::to_string(t) + "`";
    size_t at= 0;
    while ((at= out.find(token, at)) != std::string::npos)
    {
      out.replace(at, token.size(), sources[t]);
      at+= sources[t].size();
    }
  }
  return out;
}


static String_vector base_sources(const Mview_def &def)
{
  String_vector sources;
  for (const Mview_table &table : def.tables)
    sources.push_back(qualified(table.db, table.table));
  return sources;
}


static std::string with_comma(const std::string &list)
{
  return list.empty() ? list : list + ", ";
}


/** "prefix item, prefix item": every item is quoted */
static std::string column_list(const String_vector &columns,
                               const std::string &prefix)
{
  std::string out;
  for (const std::string &column : columns)
    out+= (out.empty() ? "" : ", ") + prefix + quote(column);
  return out;
}


/**
  A delta table: the referenced columns of a table instance and the sign of
  the image, -1 for an old one and 1 for a new one. It is a DECIMAL as a
  product of -1 and an unsigned integer would be out of range. The columns are
  from the
  NULL side of an outer join: they keep their types and lose NOT NULL.

  The temporary tables are Aria tables: they have no limit for the length of
  a row, are emptied quickly, and need nothing from a rollback, as every
  attempt empties them first.
*/
bool Daemon::create_delta_table(const Mview_table &table,
                                const std::string &name, Sql_error *error)
{
  std::string sql= "CREATE TEMPORARY TABLE " + name + " ENGINE=Aria AS SELECT ";
  for (const std::string &column : table.ref_columns)
    sql+= "`mvb`." + quote(column) + ", ";
  return exec(sql + "`mvo`.`mv$sign` FROM (SELECT CAST(0 AS DECIMAL(1,0)) AS "
              "`mv$sign`) AS `mvo` LEFT JOIN " +
              qualified(table.db, table.table) + " AS `mvb` ON FALSE LIMIT 0",
              error);
}


/** Does the view have the transaction of the row already */
bool Daemon::is_applied(const View &view, const Row_change &row) const
{
  if (!view.def.is_aggregate)
    return row.trx < view.applied_trx;
  return position_usable(view) && !is_after(batch.trx_ends[row.trx], view.pos);
}


/**
  Load the images of the changed rows of a table instance that the view does
  not have into its delta table. For join views only the old images.

  @param[out] count    the number of images
  @param[out] why_not  set if the images cannot be used
*/
bool Daemon::fill_delta(const View &view, size_t instance, size_t *count,
                        std::string *why_not, Sql_error *error)
{
  const Mview_table &table= view.def.tables[instance];
  const std::string &delta= view.delta[instance];
  *count= 0;
  if (exec("DELETE FROM " + delta, error))
    return true;
  if (const View *hidden= hidden_view(table))
  {
    if (!hidden->changed_count)
      return false;
    const std::string columns= with_comma(column_list(table.ref_columns, "")) +
                               "`mv$sign`";
    const std::string rows= "SELECT " + columns + " FROM " +
                            hidden->changed_rows +
                            (view.def.is_aggregate ? "" :
                                                     " WHERE `mv$sign` < 0");
    ulonglong number;
    if (exec("INSERT INTO " + delta + " (" + columns + ") " + rows, error) ||
        exec_number("SELECT COUNT(*) FROM " + delta, error, &number))
      return true;
    *count= number;
    return false;
  }
  auto changes= batch.changes.tables.find({table.db, table.table});
  if (changes == batch.changes.tables.end())
    return false;

  std::vector<int> slots;
  for (size_t k= 0; k < table.ref_columns.size(); k++)
  {
    slots.push_back(changes->second.slot(table.ref_ordinals[k]));
    if (slots.back() < 0)
    {
      *why_not= "column " + table.ref_columns[k] + " was not read";
      return false;
    }
  }
  std::string head= "INSERT INTO " + delta + " (";
  if (!slots.empty())
    head+= column_list(table.ref_columns, "") + ", ";
  head+= "`mv$sign`) VALUES ";

  std::string sql;
  size_t pending= 0;
  auto add= [&](const std::vector<Cell> &cells, const char *sign)
  {
    sql+= pending ? ",(" : head + "(";
    for (size_t k= 0; k < slots.size(); k++)
    {
      const Cell &cell= cells[slots[k]];
      if (cell.state == Cell_state::ABSENT)
        *why_not= "column " + table.ref_columns[k] + " of " + table.table +
                  " is not in a row image: this view needs "
                  "binlog_row_image=FULL";
      else if (cell.state == Cell_state::UNSUPPORTED)
        *why_not= cell.literal;
      sql+= cell.literal + ",";
    }
    sql+= std::string(sign) + ")";
    (*count)++;
    if (!why_not->empty() || ++pending < sv_in_list_chunk_size)
      return false;
    const bool failed= exec(sql, error);
    sql.clear();
    pending= 0;
    return failed;
  };

  for (const Row_change &row : changes->second.rows)
  {
    if (is_applied(view, row))
      continue;
    if (row.has_old() && row.has_new())
    {
      /* Nothing that the view refers to changed */
      bool same= true;
      for (int slot : slots)
        same&= row.before[slot].state == row.after[slot].state &&
               (row.before[slot].state == Cell_state::VALUE ||
                row.before[slot].state == Cell_state::SQL_NULL) &&
               row.before[slot].literal == row.after[slot].literal;
      if (same)
        continue;
    }
    if ((row.has_old() && add(row.before, "-1")) ||
        (row.has_new() && view.def.is_aggregate && add(row.after, "1")))
      return true;
    if (!why_not->empty())
      return false;
  }
  return pending && exec(sql, error);
}

/* ------------------------------------------------------------------ */
/* Join views                                                          */
/* ------------------------------------------------------------------ */

/** Do the old rows of the join have to be found in the base tables */
bool Daemon::join_needs_pin(const View &view) const
{
  if (!view.join_where())
    return false;
  for (size_t t= 0; t < view.def.tables.size(); t++)
  {
    const Mview_table &table= view.def.tables[t];
    if (t == view.def.root)
      continue;
    if (const View *hidden= hidden_view(table))
    {
      if (has_new_rows(*hidden))
        return true;
      continue;
    }
    auto changes= batch.changes.tables.find({table.db, table.table});
    if (changes == batch.changes.tables.end())
      continue;
    for (const Row_change &row : changes->second.rows)
      if (!is_applied(view, row))
        return true;
  }
  return false;
}


void Daemon::make_key_sets(const View &view, std::vector<Key_sets> *keys) const
{
  keys->clear();
  keys->resize(view.def.tables.size());
  for (size_t t= 0; t < view.def.tables.size(); t++)
  {
    const Mview_table &table= view.def.tables[t];
    Key_sets &sets= (*keys)[t];
    auto changes= batch.changes.tables.find({table.db, table.table});
    if (changes == batch.changes.tables.end())
      continue;
    std::vector<int> slots;
    for (unsigned ordinal : table.pk_ordinals)
      slots.push_back(changes->second.slot(ordinal));
    if (slots.empty() || *std::min_element(slots.begin(), slots.end()) < 0)
    {
      sets.problem= "the rows of " + table.table + " cannot be identified";
      continue;
    }

    /** The key of a row image; true if there is none */
    auto make_key= [&](const std::vector<Cell> &cells, std::string *key,
                       bool *has_null)
    {
      *has_null= false;
      for (size_t k= 0; k < slots.size(); k++)
      {
        const Cell &cell= cells[slots[k]];
        const bool is_null= cell.state == Cell_state::SQL_NULL;
        if (cell.state == Cell_state::UNSUPPORTED)
          sets.problem= cell.literal;
        else if (cell.state == Cell_state::ABSENT)
          sets.problem= "a row key column is not in the row image";
        else if (!cell.exact || (is_null && !table.key_nullable))
          sets.problem= "a row key has no exact literal";
        if (!sets.problem.empty())
          return true;
        *has_null|= is_null;
        *key+= (k ? "," : "") + cell.literal;
      }
      if (slots.size() > 1)
        *key= "(" + *key + ")";
      return false;
    };
    for (const Row_change &row : changes->second.rows)
    {
      if (is_applied(view, row))
        continue;
      std::string old_key, new_key;
      bool old_null, new_null;
      if ((row.has_old() && make_key(row.before, &old_key, &old_null)) ||
          (row.has_new() && make_key(row.after, &new_key, &new_null)))
        break;
      if (row.has_old())
        (old_null ? sets.old_null_keys : sets.old_keys).insert(old_key);
      if (row.has_new())
        (new_null ? sets.new_null_keys : sets.new_keys).insert(new_key);
    }
  }
}


/** Make the table of the root keys to recompute, and the delta tables */
bool Daemon::ensure_key_table(View *view, Sql_error *error)
{
  if (view->tmp_ready)
    return false;
  const Mview_table &root= view->def.tables[view->def.root];
  for (const std::string &table : view->all_tmp_tables())
    exec("DROP TEMPORARY TABLE IF EXISTS " + table, NULL);

  std::string select, columns;
  for (size_t k= 0; k < root.pk_columns.size(); k++)
  {
    select+= (k ? ", " : "") + quote(root.pk_columns[k]) + " AS " +
             view->key_cols[k];
    columns+= (k ? ", " : "") + view->key_cols[k];
  }
  select= " ENGINE=Aria AS SELECT " + select + " FROM " +
          qualified(root.db, root.table) + " LIMIT 0";
  /*
    The key only removes duplicates: without it (a column is too long) it
    works as well. It must be a UNIQUE key if a column may be NULL.
  */
  if (exec("CREATE TEMPORARY TABLE " + view->key_table + " (" +
           (root.key_nullable ? "UNIQUE" : "PRIMARY") + " KEY (" + columns +
           "))" + select, error) &&
      (is_transient(error->code) ||
       exec("CREATE TEMPORARY TABLE " + view->key_table + select, error)))
    return true;
  for (size_t t= 0; t < view->delta.size(); t++)
    if (create_delta_table(view->def.tables[t], view->delta[t], error))
      return true;
  view->tmp_ready= true;
  return false;
}


/**
  Execute head + keys + tail for all the keys, some at a time.
  @param as_values  the keys are rows of INSERT ... VALUES
  @param single     a key is one column
*/
bool Daemon::insert_keys(const std::string &head, const std::string &tail,
                         const Key_sets::Keys &keys, bool as_values,
                         bool single, Sql_error *error)
{
  std::string sql;
  size_t pending= 0;
  for (const std::string &key : keys)
  {
    sql+= pending ? "," : head;
    sql+= as_values && single ? "(" + key + ")" : key;
    if (++pending == sv_in_list_chunk_size)
    {
      if (exec(sql + tail, error))
        return true;
      sql.clear();
      pending= 0;
    }
  }
  return pending && exec(sql + tail, error);
}


/** Execute head + "lhs <=> key OR ..." + ")" for keys with a NULL */
bool Daemon::insert_null_keys(const std::string &head, const std::string &lhs,
                              const Key_sets::Keys &keys, Sql_error *error)
{
  std::string sql;
  size_t pending= 0;
  for (const std::string &key : keys)
  {
    sql+= (pending ? " OR " : head) + lhs + " <=> " + key;
    if (++pending == sv_in_list_chunk_size)
    {
      if (exec(sql + ")", error))
        return true;
      sql.clear();
      pending= 0;
    }
  }
  return pending && exec(sql + ")", error);
}


/**
  The root keys that the changed rows of a hidden view lead to: the rows of
  the view that were made from its old rows, and the root rows that its new
  rows join with now. As for the keys of base tables, but the keys come from a
  table.
*/
bool Daemon::insert_hidden_keys(const View &view, size_t instance,
                                const std::string &changed_rows,
                                const std::string &insert_k, Sql_error *error)
{
  const Mview_def &def= view.def;
  const Mview_table &root= def.tables[def.root];
  const Mview_table &table= def.tables[instance];
  if (instance == def.root)
    return exec(insert_k + "SELECT DISTINCT " +
                column_list(table.pk_columns, "") + " FROM " + changed_rows,
                error);
  std::string old_match, new_match;
  for (size_t k= 0; k < table.pk_columns.size(); k++)
  {
    const std::string key= (k ? " AND `mvh`." : "`mvh`.") +
                           quote(table.pk_columns[k]) +
                           (table.key_nullable ? " <=> " : " = ");
    old_match+= key + "`mvd`." + quote(table.key_columns[k]);
    new_match+= key + quote(table.alias) + "." + quote(table.pk_columns[k]);
  }
  const std::string from= def.from_sql.substr(strlen("FROM "));
  return exec(insert_k + "SELECT DISTINCT " +
              column_list(root.key_columns, "`mvd`.") + " FROM " +
              changed_rows + " AS `mvh` JOIN " + view.name + " AS `mvd` ON " +
              old_match + " WHERE `mvh`.`mv$sign` < 0", error) ||
         exec(insert_k + "SELECT DISTINCT " +
              column_list(root.pk_columns, quote(root.alias) + ".") +
              " FROM (" + from + ") JOIN " + changed_rows + " AS `mvh` ON " +
              new_match + " WHERE `mvh`.`mv$sign` > 0", error);
}


/**
  One attempt to apply the batch to a join view, in one transaction:

    K := root keys of the changed rows
    delete the rows of the view whose root key is in K
    insert the rows of the join whose root key is in K

  @param[out] why_not  set if the view must be refreshed instead
*/
bool Daemon::apply_join_once(View *view, const std::vector<Key_sets> &keys,
                             Sql_error *error, std::string *why_not)
{
  const Mview_def &def= view->def;
  const Mview_table &root= def.tables[def.root];
  const LEX_CSTRING db= {def.db.data(), def.db.size()};

  /* A multi-table DELETE looks for its alias in the current schema */
  thd->set_db(&db);
  if (ensure_key_table(view, error) ||
      exec("DELETE FROM " + view->key_table, error) ||
      exec("SELECT 1 FROM " + view->name + " LIMIT 0", error))
    return true;

  std::string k_cols;
  for (const std::string &column : view->key_cols)
    k_cols+= (k_cols.empty() ? "" : ", ") + column;
  const std::string insert_k= "INSERT IGNORE INTO " + view->key_table + " (" +
                              k_cols + ") ";
  const std::string root_pk= column_list(root.pk_columns,
                                         quote(root.alias) + ".");
  const std::string view_root= column_list(root.key_columns, "`mvd`.");

  for (size_t t= 0; t < def.tables.size(); t++)
  {
    const Mview_table &table= def.tables[t];
    const Key_sets &sets= keys[t];
    const bool single= table.pk_columns.size() == 1;
    if (const View *hidden= hidden_view(table))
    {
      if (hidden->changed_count &&
          insert_hidden_keys(*view, t, hidden->changed_rows, insert_k, error))
        return true;
      continue;
    }
    if (sets.empty())
      continue;
    if (t == def.root)
    {
      for (const Key_sets::Keys *set : {&sets.old_keys, &sets.new_keys,
                                        &sets.old_null_keys,
                                        &sets.new_null_keys})
        if (insert_keys(insert_k + "VALUES ", "", *set, true, single, error))
          return true;
      continue;
    }
    std::string view_t= column_list(table.key_columns, "`mvd`.");
    std::string base_t= column_list(table.pk_columns,
                                    quote(table.alias) + ".");
    if (!single)
    {
      view_t= "(" + view_t + ")";
      base_t= "(" + base_t + ")";
    }
    /* Old keys: the rows of the view that were made from the row */
    const std::string old_head= insert_k + "SELECT DISTINCT " + view_root +
                                " FROM " + view->name + " AS `mvd` WHERE ";
    /*
      New keys: the root rows that the row joins with now. The condition
      makes the outer joins to the table inner joins. The WHERE of the view
      is not used: a root row whose only match fails it loses its
      NULL-extended row.
    */
    const std::string new_head= insert_k + "SELECT DISTINCT " + root_pk + " " +
                                def.from_sql + " WHERE ";
    if (insert_keys(old_head + view_t + " IN (", ")", sets.old_keys, false,
                    single, error) ||
        insert_null_keys(old_head + "(", view_t, sets.old_null_keys, error) ||
        insert_keys(new_head + base_t + " IN (", ")", sets.new_keys, false,
                    single, error) ||
        insert_null_keys(new_head + "(", base_t, sets.new_null_keys, error))
      return true;
  }

  if (view->join_where())
  {
    /*
      Old rows of the join that the WHERE filtered out are not in the view,
      but when they go away a NULL-extended row may appear. They are found
      through the join: every changed instance in turn is its old images and
      must be matched. Every other changed instance is tried as its base table
      (rows that did not change) and as its old images (rows that changed in
      the same batch). An old row of the join is made of old images and of
      rows that are still there, so one of the combinations has it.
    */
    std::vector<size_t> changed;
    for (size_t t= 0; t < def.tables.size(); t++)
    {
      if (t == def.root)
        continue;
      size_t rows;
      if (fill_delta(*view, t, &rows, why_not, error))
        return true;
      if (!why_not->empty())
        return false;
      if (rows)
        changed.push_back(t);
    }
    if (changed.size() > 4)
    {
      *why_not= "too many tables changed at once";
      return false;
    }
    for (size_t target : changed)
    {
      std::vector<size_t> others;
      for (size_t t : changed)
        if (t != target)
          others.push_back(t);
      for (uint mask= 0; mask < (1U << others.size()); mask++)
      {
        String_vector sources= base_sources(def);
        sources[target]= view->delta[target];
        for (size_t o= 0; o < others.size(); o++)
          if (mask & (1U << o))
          {
            /* A temporary table can be used once per statement: see below */
            sources[others[o]]= view->delta[others[o]];
          }
        if (exec(insert_k + "SELECT DISTINCT " + root_pk + " " +
                 from_clause(def, sources) + " WHERE " +
                 quote(def.tables[target].alias) + ".`mv$sign` IS NOT NULL",
                 error))
          return true;
      }
    }
  }

  ulonglong count;
  if (exec_number("SELECT COUNT(*) FROM " + view->key_table, error, &count))
    return true;
  if (!count)
    return false;

  std::string on, match;
  for (size_t k= 0; k < root.pk_columns.size(); k++)
  {
    on+= (k ? " AND `mvd`." : "`mvd`.") + quote(root.key_columns[k]) +
         (root.key_nullable ? " <=> " : " = ") + "`mvk`." + view->key_cols[k];
    match+= (k ? " AND " : "") + quote(root.alias) + "." +
            quote(root.pk_columns[k]) + " <=> `mvk`." + view->key_cols[k];
  }
  if (!view->transactional)
    torn= true;
  const std::string changed_from= " FROM " + view->name + " AS `mvd` JOIN " +
                                  view->key_table + " AS `mvk` ON " + on;
  /*
    A key can be in the table more than once: UNIQUE allows that if a column
    is NULL, and there may be no key. A changed row counts once.
  */
  const std::string captured_from= " FROM " + view->name + " AS `mvd` JOIN "
                                   "(SELECT DISTINCT * FROM " +
                                   view->key_table + ") AS `mvk` ON " + on;
  if (capture_rows(view, "`mvd`.", captured_from, "-1", error) ||
      exec("DELETE `mvd`" + changed_from, error))
    return true;

  std::string sql= "INSERT INTO " + view->name + " (" + def.detail_columns +
                   ") " + def.detail_select + " " + def.from_sql + " WHERE ";
  if (!def.where_sql.empty())
    sql+= "(" + def.where_sql + ") AND ";
  if (root.key_nullable)
    sql+= "EXISTS (SELECT 1 FROM " + view->key_table + " AS `mvk` WHERE " +
          match + ")";
  else
    sql+= (root.pk_columns.size() == 1 ? root_pk : "(" + root_pk + ")") +
          " IN (SELECT " + k_cols + " FROM " + view->key_table + ")";
  return exec(sql, error) ||
         capture_rows(view, "`mvd`.", captured_from, "1", error);
}


Result Daemon::apply_join_view(View *view, bool allow_defer, bool *waits)
{
  uint attempt= 0;
  std::vector<Key_sets> keys;
  make_key_sets(*view, &keys);
  bool empty= true;
  for (const Key_sets &sets : keys)
  {
    if (!sets.problem.empty())
      return refresh_view(view, sets.problem);
    empty&= sets.empty();
  }
  if (!empty && join_needs_pin(*view) && !is_pinned(*view))
  {
    *waits= true;
    return allow_defer ? Result::OK : Result::REPIN;
  }
  while (!empty)
  {
    Sql_error error;
    std::string why_not;
    if (!apply_join_once(view, keys, &error, &why_not))
    {
      if (!why_not.empty())
      {
        end_transaction(false);
        return refresh_view(view, why_not);
      }
      if (!end_transaction(true, &error))
      {
        torn= false;
        break;
      }
    }
    view->tmp_ready= false;                     // made again
    bool give_up;
    const Result next= after_error(error, &attempt, &give_up, "the update",
                                   *view);
    if (torn && next != Result::STOP)
      return refresh_view(view, "an update of it failed and cannot be undone");
    if (next != Result::OK)
      return next;
    if (give_up)
      return refresh_view(view, "its changes could not be applied");
  }
  view->applied_trx= (unsigned) batch.trx_ends.size();
  return Result::OK;
}

/* ------------------------------------------------------------------ */
/* Aggregate views                                                     */
/* ------------------------------------------------------------------ */

/*
  The table of an aggregate view has one row per group: the group columns,
  the number of rows of the group and the aggregate states (sql/mview.h). The
  images of the changed rows are loaded into a "delta" table per table
  instance, and the FROM clause of the view is evaluated with delta tables in
  the place of base tables.

  A view that reads its base tables for this (every view but one of a single
  table that can be maintained with deltas) must see them exactly as of the
  end of the batch. The daemon "pins" them: it takes the metadata lock of
  LOCK TABLES ... READ, which waits for the transactions that wrote them, and
  the end of the binary log is what they have. The log is read up to there,
  the views are updated and the locks released. For InnoDB tables the locks
  are held only until a transaction with a consistent snapshot is open.

  Adding deltas is not idempotent. The state table of the view has the
  position that the view is exact as of. It is read first in the transaction
  that changes the view, only later changes are added, and it is set to the
  end of the batch in the same transaction.
*/

void Daemon::load_index_files()
{
  LOG_INFO info;
  index_files.clear();
  mysql_bin_log.lock_index();
  for (int error= mysql_bin_log.find_log_pos(&info, NullS, false); !error;
       error= mysql_bin_log.find_next_log(&info, false))
    index_files.push_back(file_name(info.log_file_name));
  mysql_bin_log.unlock_index();
}


/** The place of a file in the index of the binary log; -1: not there */
int Daemon::file_ordinal(const std::string &name) const
{
  auto it= std::find(index_files.begin(), index_files.end(), name);
  return it == index_files.end() ? -1 : (int) (it - index_files.begin());
}


bool Daemon::is_after(const Position &a, const Position &b) const
{
  if (a.file == b.file)
    return a.pos > b.pos;
  return file_ordinal(a.file) > file_ordinal(b.file);
}


/**
  Does the view have every change of its base tables that is before this
  position because CREATE or REFRESH filled it later. The views are often
  created before the daemon has read the statements that made their tables,
  and it can take long to fill them again.
*/
bool Daemon::is_filled_after(const Mview_def &def, const Position &pos) const
{
  const Position filled= {def.filled_file, (my_off_t) def.filled_pos};
  return file_ordinal(filled.file) >= 0 && file_ordinal(pos.file) >= 0 &&
         !is_after(pos, filled);
}


bool Daemon::read_view_position(View *view, bool for_update, Sql_error *error)
{
  Result_rows rows;
  view->pos_valid= false;
  if (exec("SELECT binlog_file, binlog_pos FROM " + view->state_table +
           " LIMIT 1" + (for_update ? " FOR UPDATE" : ""), error, &rows))
    return true;
  if (rows.size() == 1 && rows[0].size() == 2 && !rows[0][0].first &&
      !rows[0][1].first && !rows[0][0].second.empty())
  {
    view->pos.file= file_name(rows[0][0].second);
    view->pos.pos= strtoull(rows[0][1].second.c_str(), NULL, 10);
    view->pos_valid= true;
  }
  return false;
}


/**
  Does the batch have rows of the base tables of the view, or of the hidden
  views that it reads, that it does not have
*/
bool Daemon::has_new_rows(const View &view) const
{
  for (const Mview_table &table : view.def.tables)
  {
    if (const View *hidden= hidden_view(table))
    {
      if (has_new_rows(*hidden))
        return true;
      continue;
    }
    auto changes= batch.changes.tables.find({table.db, table.table});
    if (changes == batch.changes.tables.end())
      continue;
    for (const Row_change &row : changes->second.rows)
      if (!is_applied(view, row))
        return true;
  }
  return false;
}


static std::string group_alias(size_t k)
{
  return "`mvg" + std::to_string(k) + "`";
}

/** "(e0) AS `mvg0`, (e1) AS `mvg1`" */
static std::string group_select(const Mview_def &def)
{
  std::string out;
  for (size_t k= 0; k < def.group_exprs.size(); k++)
    out+= (k ? ", (" : "(") + def.group_exprs[k] + ") AS " + group_alias(k);
  return out;
}

/** "`mvg0`, `mvg1`" */
static std::string group_aliases(const Mview_def &def,
                                 const std::string &prefix)
{
  std::string out;
  for (size_t k= 0; k < def.group_exprs.size(); k++)
    out+= (k ? ", " : "") + prefix + group_alias(k);
  return out;
}

static std::string group_by(const Mview_def &def)
{
  return def.group_exprs.empty() ? "" : " GROUP BY " + group_aliases(def, "");
}

/** Something before a list of other columns */
/** The columns that are written: groups, count and states */
static std::string view_columns(const Mview_def &def)
{
  std::string out= with_comma(column_list(def.view_group_columns, "")) +
                   quote(def.count_column);
  for (const Mview_agg_state &state : def.states)
    out+= ", " + quote(state.column);
  return out;
}

/** "`mvv`.`g0` <=> `mvd`.`mvg0` AND ..." */
static std::string group_match(const Mview_def &def)
{
  std::string out;
  for (size_t k= 0; k < def.group_exprs.size(); k++)
    out+= (k ? " AND `mvv`." : "`mvv`.") + quote(def.view_group_columns[k]) +
          " <=> `mvd`." + group_alias(k);
  return out.empty() ? "TRUE" : out;
}

static std::string delta_column(size_t state)
{
  return "`mvd_s" + std::to_string(state) + "`";
}

static std::string lost_column(size_t state)
{
  return "`mvd_l" + std::to_string(state) + "`";
}

static bool is_min_max(const Mview_agg_state &state)
{
  return state.kind == Mview_agg_state::MIN ||
         state.kind == Mview_agg_state::MAX;
}


/**
  One term of the change of the groups: the weighted number of rows and the
  weighted states of the rows of a join, per group.

  @param weight  the weight of a row, 1 or -1
  @param single  one instance is its delta table: the rows of weight 1 are
                 rows of the join as it is now, so their values are candidates
                 for MIN and MAX. With several delta tables the rows are
                 corrections, and every value means that the MIN or MAX of the
                 group has to be computed again.
  @param[out] columns  the number of columns
*/
static std::string delta_term(const Mview_def &def, const std::string &from,
                              const std::string &weight, bool single,
                              size_t *columns)
{
  std::string sql= "SELECT " + with_comma(group_select(def)) +
                   "COALESCE(SUM(" + weight + "), 0) AS `mvd_cnt`";
  *columns= def.group_exprs.size() + 1;
  for (size_t i= 0; i < def.states.size(); i++)
  {
    const Mview_agg_state &state= def.states[i];
    const std::string arg= "(" + state.arg_sql + ")";
    (*columns)++;
    switch (state.kind) {
    case Mview_agg_state::COUNT:
      sql+= ", COALESCE(SUM(" + weight + " * (" + arg + " IS NOT NULL)), 0)";
      break;
    case Mview_agg_state::SUM:
      sql+= ", COALESCE(SUM(" + weight + " * " + arg + "), 0)";
      break;
    case Mview_agg_state::MIN:
    case Mview_agg_state::MAX:
      sql+= std::string(state.kind == Mview_agg_state::MIN ? ", MIN" :
                                                             ", MAX") +
            "(CASE WHEN " + (single ? weight + " > 0" : "FALSE") + " THEN " +
            arg + " END)";
      break;
    case Mview_agg_state::RECOMPUTE:
      DBUG_ASSERT(0);                           // not delta capable
      break;
    }
    sql+= " AS " + delta_column(i);
    if (is_min_max(state))
    {
      (*columns)++;
      sql+= ", COALESCE(SUM(" + (single ? weight + " < 0 AND " : "") + arg +
            " IS NOT NULL), 0) AS " + lost_column(i);
    }
  }
  sql+= " " + from;
  if (!def.where_sql.empty())
    sql+= " WHERE (" + def.where_sql + ")";
  return sql + group_by(def);
}


/**
  Make the DOUBLE(M,D) columns of a temporary table DOUBLE columns. An
  expression like STDDEV(c) or d / 3 can have such a type, and its values would
  be rounded: the groups would not be found again.
*/
bool Daemon::widen_doubles(const std::string &table, Sql_error *error)
{
  Result_rows columns;
  if (exec("SHOW COLUMNS FROM " + table, error, &columns))
    return true;
  std::string changes;
  for (const Result_row &column : columns)
    if (!column[1].second.compare(0, 7, "double("))
      changes+= (changes.empty() ? " MODIFY " : ", MODIFY ") +
                quote(column[0].second) + " DOUBLE NULL";
  return !changes.empty() && exec("ALTER TABLE " + table + changes, error);
}


/**
  The temporary tables of an aggregate view:
    delta  the images of the changed rows, one table per instance
    gd     the terms of the changes of the groups
    gs     the changes of the groups, one row per group
    nv     the new rows of the groups
    rg     the groups that are computed again from the base tables
*/
bool Daemon::ensure_agg_tables(View *view, Sql_error *error)
{
  if (view->tmp_ready)
    return false;
  const Mview_def &def= view->def;
  const std::string create= "CREATE TEMPORARY TABLE ";
  const std::string as= " ENGINE=Aria AS SELECT ";
  for (const std::string &table : view->all_tmp_tables())
    exec("DROP TEMPORARY TABLE IF EXISTS " + table, NULL);
  for (size_t t= 0; t < def.tables.size(); t++)
    if (create_delta_table(def.tables[t], view->delta[t], error))
      return true;
  size_t columns;
  if (def.delta_capable &&
      (exec(create + view->gd + " ENGINE=Aria AS " +
            delta_term(def, def.from_sql, "CAST(1 AS SIGNED)", true,
                       &columns) + " LIMIT 0", error) ||
       widen_doubles(view->gd, error) ||
       exec(create + view->gs + as + "* FROM " + view->gd + " LIMIT 0",
            error) ||
       exec(create + view->nv + as + view_columns(def) + " FROM " +
            view->name + " LIMIT 0", error)))
    return true;
  if (!view->rg.empty() &&
      (exec(create + view->rg + as + group_select(def) + " " + def.from_sql +
            " LIMIT 0", error) ||
       widen_doubles(view->rg, error)))
    return true;
  view->tmp_ready= true;
  return false;
}


/**
  Compute the groups of rg (the one row of a view without GROUP BY) from the
  base tables and insert them into the view.
*/
bool Daemon::recompute_groups(const View &view, Sql_error *error)
{
  const Mview_def &def= view.def;
  std::string sql= "SELECT " + with_comma(group_select(def)) + "COUNT(*)";
  for (const Mview_agg_state &state : def.states)
    sql+= ", " + state.full_sql;
  sql+= " " + def.from_sql;
  std::string where= def.where_sql.empty() ? "" : "(" + def.where_sql + ")";
  if (!def.group_exprs.empty())
  {
    where+= (where.empty() ? "" : " AND ") +
            ("EXISTS (SELECT 1 FROM " + view.rg) + " AS `mvr` WHERE ";
    for (size_t k= 0; k < def.group_exprs.size(); k++)
      where+= (k ? " AND `mvr`." : "`mvr`.") + group_alias(k) + " <=> (" +
              def.group_exprs[k] + ")";
    where+= ")";
  }
  if (!where.empty())
    sql+= " WHERE " + where;
  return copy_rows(sql + group_by(def),
                   def.group_exprs.size() + 1 + def.states.size(),
                   "INSERT INTO " + view.name + " (" + view_columns(def) +
                   ") VALUES ", error);
}


/**
  Add the changes of the groups to a view.

    gd := for every non-empty subset U of the changed instances the join with
          the delta tables of U, weighted with (-1)^(|U|+1) * the signs
    gs := gd summed by group
    the groups whose MIN or MAX may have lost its value go to rg
    nv := the other groups of gs with their new count and states
    delete the groups of gs from the view and insert nv, without the groups
    that have no rows any more
    compute the groups of rg from the base tables
*/
bool Daemon::apply_delta(View *view, const std::vector<size_t> &changed,
                         Sql_error *error, Outcome *outcome)
{
  const Mview_def &def= view->def;
  const bool grouped= !def.group_exprs.empty();
  if (changed.size() > 4)
  {
    *outcome= Outcome::NEED_REFRESH;
    return false;
  }
  for (uint mask= 1; mask < (1U << changed.size()); mask++)
  {
    String_vector sources= base_sources(def);
    std::string weight;
    size_t bits= 0, columns;
    for (size_t c= 0; c < changed.size(); c++)
    {
      if (!(mask & (1U << c)))
        continue;
      bits++;
      sources[changed[c]]= view->delta[changed[c]];
      weight+= " * " + quote(def.tables[changed[c]].alias) + ".`mv$sign`";
    }
    weight= (bits % 2 ? "(1" : "(-1") + weight + ")";
    const std::string term= delta_term(def, from_clause(def, sources), weight,
                                       bits == 1, &columns);
    if (bits < def.tables.size() ?
        copy_rows(term, columns, "INSERT INTO " + view->gd + " VALUES ",
                  error) :
        exec("INSERT INTO " + view->gd + " " + term, error))
      return true;
  }

  std::string sum= "INSERT INTO " + view->gs + " SELECT " +
                   with_comma(group_aliases(def, "")) + "SUM(`mvd_cnt`)";
  std::string lost;
  for (size_t i= 0; i < def.states.size(); i++)
  {
    if (is_min_max(def.states[i]))
    {
      sum+= (def.states[i].kind == Mview_agg_state::MIN ? ", MIN(" :
                                                          ", MAX(") +
            delta_column(i) + "), SUM(" + lost_column(i) + ")";
      lost+= (lost.empty() ? "`mvd`." : " OR `mvd`.") + lost_column(i) + " > 0";
    }
    else
      sum+= ", SUM(" + delta_column(i) + ")";
  }
  if (exec(sum + " FROM " + view->gd + group_by(def), error))
    return true;

  ulonglong lost_groups= 0;
  if (!lost.empty() &&
      exec_number("SELECT COUNT(*) FROM " + view->gs + " AS `mvd` WHERE " +
                  lost, error, &lost_groups))
    return true;
  if (lost_groups && !is_pinned(*view))
  {
    *outcome= Outcome::NEED_PIN;                // base tables have to be read
    return false;
  }
  const std::string kept= lost.empty() ? "TRUE" : "NOT (" + lost + ")";
  if (lost_groups && grouped &&
      exec("INSERT INTO " + view->rg + " SELECT " +
           group_aliases(def, "`mvd`.") + " FROM " + view->gs +
           " AS `mvd` WHERE " + lost, error))
    return true;

  /*
    The new rows are computed before anything is changed, so that no
    expression depends on the order of assignments.
  */
  std::string existing= with_comma(column_list(def.view_group_columns,
                                               "`mvv`."));
  std::string fresh= with_comma(group_aliases(def, "`mvd`."));
  existing+= "`mvv`." + quote(def.count_column) + " + `mvd`.`mvd_cnt`";
  fresh+= "`mvd`.`mvd_cnt`";
  for (size_t i= 0; i < def.states.size(); i++)
  {
    const Mview_agg_state &state= def.states[i];
    const std::string old= "`mvv`." + quote(state.column);
    const std::string delta= "`mvd`." + delta_column(i);
    if (state.kind == Mview_agg_state::SUM)
    {
      /* NULL if no row has a value: see the COUNT state of the argument */
      const size_t c= state.count_state;
      const std::string count= "`mvd`." + delta_column(c);
      existing+= ", IF(`mvv`." + quote(def.states[c].column) + " + " + count +
                 " = 0, NULL, COALESCE(" + old + ", 0) + " + delta + ")";
      fresh+= ", IF(" + count + " = 0, NULL, " + delta + ")";
    }
    else if (is_min_max(state))
    {
      existing+= ", CASE WHEN " + old + " IS NULL THEN " + delta + " WHEN " +
                 delta + " IS NULL THEN " + old + " ELSE " +
                 (state.kind == Mview_agg_state::MIN ? "LEAST(" :
                                                       "GREATEST(") +
                 old + ", " + delta + ") END";
      fresh+= ", " + delta;
    }
    else
    {
      existing+= ", " + old + " + " + delta;
      fresh+= ", " + delta;
    }
  }
  const std::string match= group_match(def);
  if (exec("INSERT INTO " + view->nv + " SELECT " + existing + " FROM " +
           view->name + " AS `mvv` JOIN " + view->gs + " AS `mvd` ON " +
           match + " WHERE " + kept, error) ||
      exec("INSERT INTO " + view->nv + " SELECT " + fresh + " FROM " +
           view->gs + " AS `mvd` WHERE " + kept +
           " AND NOT EXISTS (SELECT 1 FROM " + view->name +
           " AS `mvv` WHERE " + match + ")", error))
    return true;

  if (!view->transactional)
    torn= true;
  const std::string changed_from= " FROM " + view->name + " AS `mvv` JOIN " +
                                  view->gs + " AS `mvd` ON " + match;
  return capture_rows(view, "`mvv`.", changed_from, "-1", error) ||
         exec("DELETE `mvv`" + changed_from, error) ||
         /* A view without GROUP BY always has its row */
         exec("INSERT INTO " + view->name + " (" + view_columns(def) +
              ") SELECT " + view_columns(def) + " FROM " + view->nv +
              (grouped ? " WHERE " + quote(def.count_column) + " <> 0" : ""),
              error) ||
         (lost_groups && recompute_groups(*view, error)) ||
         capture_rows(view, "`mvv`.", changed_from, "1", error);
}


/**
  Other aggregate views: find the groups that may have changed, delete them
  and compute them from the base tables.

  The groups are those of the rows of the join in which, for one changed
  instance in turn, the instance is its delta table, every other changed
  instance is its base table or the old images of its delta table, and every
  NULL-supplying instance is its base table or empty (for the NULL-extended
  rows). The changed instance is empty, too, if it is NULL-supplying: a row
  whose last match went away is a new NULL-extended row, and the delta table
  matches it. The WHERE is not used: more groups than needed do no harm.
*/
bool Daemon::apply_recompute(View *view, const std::vector<size_t> &changed,
                             Sql_error *error, Outcome *outcome)
{
  const Mview_def &def= view->def;
  const size_t n= def.tables.size();
  if (def.group_exprs.empty())
  {
    if (!view->transactional)
      torn= true;
    const std::string all= " FROM " + view->name + " AS `mvv`";
    return capture_rows(view, "`mvv`.", all, "-1", error) ||
           exec("DELETE FROM " + view->name, error) ||
           recompute_groups(*view, error) ||
           capture_rows(view, "`mvv`.", all, "1", error);
  }

  const String_vector bases= base_sources(def);
  String_vector statements;
  for (size_t target : changed)
  {
    std::vector<String_vector> options(n);
    size_t combinations= 1;
    for (size_t t= 0; t < n; t++)
    {
      if (t == target)
      {
        options[t].push_back(view->delta[t]);
        if (def.tables[t].null_supplying)
          options[t].push_back("(SELECT * FROM " + bases[t] +
                               " WHERE FALSE)");
      }
      else
      {
        options[t].push_back(bases[t]);
        if (std::find(changed.begin(), changed.end(), t) != changed.end())
          options[t].push_back("(SELECT * FROM " + view->delta[t] +
                               " WHERE `mv$sign` < 0)");
        if (def.tables[t].null_supplying)
          options[t].push_back("(SELECT * FROM " + bases[t] +
                               " WHERE FALSE)");
      }
      combinations*= options[t].size();
      if (statements.size() + combinations > 64)
      {
        *outcome= Outcome::NEED_REFRESH;
        return false;
      }
    }
    for (size_t c= 0; c < combinations; c++)
    {
      String_vector sources;
      size_t rest= c;
      for (size_t t= 0; t < n; t++)
      {
        sources.push_back(options[t][rest % options[t].size()]);
        rest/= options[t].size();
      }
      const std::string statement= "SELECT DISTINCT " + group_select(def) +
                                   " " + from_clause(def, sources);
      if (std::find(statements.begin(), statements.end(), statement) ==
          statements.end())
        statements.push_back(statement);
    }
  }
  for (const std::string &statement : statements)
    if (copy_rows(statement, def.group_exprs.size(),
                  "INSERT INTO " + view->rg + " VALUES ", error))
      return true;
  if (!view->transactional)
    torn= true;
  const std::string changed_from= " FROM " + view->name + " AS `mvv` JOIN "
                                  "(SELECT DISTINCT * FROM " + view->rg +
                                  ") AS `mvd` ON " + group_match(def);
  return capture_rows(view, "`mvv`.", changed_from, "-1", error) ||
         exec("DELETE `mvv`" + changed_from, error) ||
         recompute_groups(*view, error) ||
         capture_rows(view, "`mvv`.", changed_from, "1", error);
}


/**
  One attempt to apply the batch to an aggregate view, in one transaction.

  @param commit         end the transaction; otherwise the caller does it
  @param[out] outcome   NEED_PIN: the base tables must be locked first.
                        NEED_REFRESH: see *why. The caller rolls back.
  @param[out] advanced  the position of the view changes
*/
bool Daemon::apply_agg_once(View *view, bool commit, Sql_error *error,
                            Outcome *outcome, std::string *why, bool *advanced)
{
  const Mview_def &def= view->def;
  const LEX_CSTRING db= {def.db.data(), def.db.size()};
  *outcome= Outcome::DONE;
  *advanced= false;
  thd->set_db(&db);
  /*
    The metadata lock of the view: a REFRESH that is running ends before the
    position is read, and none starts before the commit.
  */
  if (ensure_agg_tables(view, error) ||
      exec("SELECT 1 FROM " + view->name + " LIMIT 0", error) ||
      read_view_position(view, true, error))
    return true;
  if (!position_usable(*view))
  {
    *outcome= Outcome::NEED_REFRESH;
    *why= "its position is not in the binary log";
    return false;
  }
  bool hidden_rows= false;
  for (const Mview_table &table : def.tables)
    if (const View *hidden= hidden_view(table))
      hidden_rows|= hidden->changed_count > 0;
  const bool newer= is_after(batch.end, view->pos);
  if (!newer && !hidden_rows)
    return commit && end_transaction(true, error);  // it has all of the batch

  for (const std::string *table : {&view->gd, &view->gs, &view->nv, &view->rg})
    if (!table->empty() && exec("DELETE FROM " + *table, error))
      return true;
  std::vector<size_t> changed;
  for (size_t t= 0; t < def.tables.size(); t++)
  {
    size_t rows;
    if (fill_delta(*view, t, &rows, why, error))
      return true;
    if (!why->empty())
    {
      *outcome= Outcome::NEED_REFRESH;
      return false;
    }
    if (rows)
      changed.push_back(t);
  }
  if (!changed.empty())
  {
    if (reads_base_tables(*view) && !is_pinned(*view))
    {
      *outcome= Outcome::NEED_PIN;
      return false;
    }
    if (def.delta_capable ? apply_delta(view, changed, error, outcome) :
                            apply_recompute(view, changed, error, outcome))
      return true;
    if (*outcome == Outcome::NEED_REFRESH)
      *why= "too many tables changed at once";
    if (*outcome != Outcome::DONE)
      return false;
  }
  if (!newer)
    return false;
  if (exec("UPDATE " + view->state_table + " SET binlog_file = _utf8mb4 X'" +
           to_hex(batch.end.file) + "', binlog_pos = " +
           std::to_string(batch.end.pos), error))
    return true;
  *advanced= true;
  if (!commit)
    return false;
  if (end_transaction(true, error))
    return true;
  torn= false;
  view->pos= batch.end;
  view->force_pin= view->no_snapshot= false;
  return false;
}


Result Daemon::apply_agg_view(View *view, bool allow_defer, bool *waits)
{
  if (!position_usable(*view))
    return refresh_view(view, "its position is not in the binary log");
  const bool new_rows= has_new_rows(*view);
  /*
    The position follows the reader to the next file also without changes, so
    that the file it names can be purged.
  */
  if (!new_rows && view->pos.file == batch.end.file)
    return Result::OK;
  if (allow_defer && new_rows && reads_base_tables(*view) && !is_pinned(*view))
  {
    *waits= true;
    return Result::OK;
  }
  uint attempt= 0;
  for (;;)
  {
    Sql_error error;
    Outcome outcome;
    std::string why;
    bool advanced;
    if (!apply_agg_once(view, true, &error, &outcome, &why, &advanced))
    {
      if (outcome == Outcome::DONE)
        return Result::OK;
      end_transaction(false);
      if (outcome == Outcome::NEED_REFRESH)
        return refresh_view(view, why);
      view->force_pin= true;
      *waits= true;
      return allow_defer ? Result::OK : Result::REPIN;
    }
    view->tmp_ready= false;                     // made again
    bool give_up;
    const Result next= after_error(error, &attempt, &give_up, "the update",
                                   *view);
    if (torn && next != Result::STOP)
      return refresh_view(view, "an update of it failed and cannot be undone");
    if (next != Result::OK)
      return next;
    if (give_up)
      return refresh_view(view, "its changes could not be applied");
  }
}

/* ------------------------------------------------------------------ */
/* Trees of views                                                      */
/* ------------------------------------------------------------------ */

/*
  A view with common table expressions or derived tables is a tree of views:
  each of these is a hidden view, whose table the views above it read as a
  base table (Mview_def::hidden_views).

  The daemon changes all the views of a tree in one transaction, a view after
  the views that it reads. The binary log has no rows of the tables of hidden
  views. So before the daemon deletes rows of a hidden view, and after it has
  inserted the new ones, it copies them to a temporary table (changed_rows),
  with the sign that they have in a delta table. The views above take the
  changes from there, where they take the changes of a base table from the
  batch.

  The table of a hidden view is never locked for a pin: only this transaction
  changes it. All of the tree waits when a view of it needs locks on base
  tables. The view of the user stands for the tree: it is what is refreshed,
  what is stale, and what the state file knows.
*/

/** The table for the changed rows of a hidden view: the columns that the views
    above it read */
bool Daemon::ensure_changed_rows(View *view, Sql_error *error)
{
  auto table= tracked.find(view->key);
  if (table == tracked.end())
    return false;                               // nothing reads it
  Mview_table columns;
  columns.db= view->def.db;
  columns.table= view->def.name;
  for (unsigned ordinal : table->second.columns)
    columns.ref_columns.push_back(table->second.base->columns[ordinal]);
  exec("DROP TEMPORARY TABLE IF EXISTS " + view->changed_rows, NULL);
  return create_delta_table(columns, view->changed_rows, error);
}


/**
  Add rows of a hidden view to its changed rows.
  @param alias  "`alias`." of its table in from
  @param from   " FROM ..."
  @param sign   "-1": the rows that will be deleted, "1": the new rows
*/
bool Daemon::capture_rows(View *view, const std::string &alias,
                          const std::string &from, const char *sign,
                          Sql_error *error)
{
  if (view->def.owner.empty())
    return false;
  String_vector columns;
  const Tracked_table &table= tracked.at(view->key);
  for (unsigned ordinal : table.columns)
    columns.push_back(table.base->columns[ordinal]);
  return exec("INSERT INTO " + view->changed_rows + " (" +
              column_list(columns, "") + ", `mv$sign`) SELECT " +
              column_list(columns, alias) + ", " + sign + from, error) ||
         exec_number("SELECT COUNT(*) FROM " + view->changed_rows, error,
                     &view->changed_count);
}


/**
  One attempt to apply the batch to the views of a tree, in one transaction.
  The caller rolls back if it fails, or if the outcome is not DONE.
*/
bool Daemon::apply_tree_once(View *root, Sql_error *error, Outcome *outcome,
                             std::string *why)
{
  const LEX_CSTRING db= {root->def.db.data(), root->def.db.size()};
  std::vector<View*> advanced_views;
  *outcome= Outcome::DONE;
  thd->set_db(&db);
  /* The temporary tables first: ALTER TABLE ends a transaction */
  for (View *view : root->tree)
  {
    const bool hidden= view != root;
    /* These drop all the temporary tables of the view if it is not ready */
    const bool make= !view->tmp_ready;
    if (view->def.is_aggregate ? ensure_agg_tables(view, error) :
                                 ensure_key_table(view, error))
      return true;
    if (hidden && (make ? ensure_changed_rows(view, error) :
                          exec("DELETE FROM " + view->changed_rows, error)))
      return true;
    view->changed_count= 0;
  }
  if (end_transaction(true, error) ||
      /* A REFRESH locks the view first, too */
      exec("SELECT 1 FROM " + root->name + " LIMIT 0", error))
    return true;

  for (View *view : root->tree)
  {
    if (view->def.is_aggregate)
    {
      bool advanced;
      if (apply_agg_once(view, false, error, outcome, why, &advanced))
        return true;
      if (*outcome == Outcome::NEED_PIN)
        view->force_pin= true;
      if (*outcome != Outcome::DONE)
        return false;
      if (advanced)
        advanced_views.push_back(view);
      continue;
    }
    std::vector<Key_sets> keys;
    make_key_sets(*view, &keys);
    bool empty= true;
    for (size_t t= 0; t < keys.size(); t++)
    {
      if (!keys[t].problem.empty())
      {
        *outcome= Outcome::NEED_REFRESH;
        *why= keys[t].problem;
        return false;
      }
      const View *hidden= hidden_view(view->def.tables[t]);
      empty&= keys[t].empty() && !(hidden && hidden->changed_count);
    }
    if (!empty && apply_join_once(view, keys, error, why))
      return true;
    if (!why->empty())
    {
      *outcome= Outcome::NEED_REFRESH;
      return false;
    }
  }
  if (end_transaction(true, error))
    return true;
  torn= false;
  for (View *view : advanced_views)
  {
    view->pos= batch.end;
    view->force_pin= false;
  }
  return false;
}


Result Daemon::apply_tree(View *root, bool allow_defer, bool *waits)
{
  bool new_rows= false, follow= false;
  for (const View *view : root->tree)
  {
    new_rows|= has_new_rows(*view);
    if (!view->def.is_aggregate)
      continue;
    if (!position_usable(*view))
      return refresh_view(root, "its position is not in the binary log");
    follow|= view->pos.file != batch.end.file;
  }
  if (new_rows && needs_lock(*root))
  {
    for (const View *view : root->tree)
    {
      if (needs_lock_alone(*view) && !is_pinned(*view))
      {
        *waits= true;
        return allow_defer ? Result::OK : Result::REPIN;
      }
    }
  }
  uint attempt= 0;
  while (new_rows || follow)
  {
    Sql_error error;
    Outcome outcome;
    std::string why;
    if (!apply_tree_once(root, &error, &outcome, &why))
    {
      if (outcome == Outcome::DONE)
        break;
      end_transaction(false);
      if (outcome == Outcome::NEED_REFRESH)
        return refresh_view(root, why);
      if (torn)
        return refresh_view(root, "an update of it cannot be undone");
      *waits= true;
      return allow_defer ? Result::OK : Result::REPIN;
    }
    for (View *view : root->tree)
      view->tmp_ready= false;                   // made again
    bool give_up;
    const Result next= after_error(error, &attempt, &give_up, "the update",
                                   *root);
    if (torn && next != Result::STOP)
      return refresh_view(root, "an update of it failed and cannot be undone");
    if (next != Result::OK)
      return next;
    if (give_up)
      return refresh_view(root, "its changes could not be applied");
  }
  for (View *view : root->tree)
    view->applied_trx= (unsigned) batch.trx_ends.size();
  return Result::OK;
}

/* ------------------------------------------------------------------ */
/* Locking of base tables                                              */
/* ------------------------------------------------------------------ */

bool Daemon::is_pinned(const View &view) const
{
  if (snapshot_open && view.tree.empty() && view.def.owner.empty())
    return std::find(snapshot_views.begin(), snapshot_views.end(), &view) !=
           snapshot_views.end();
  /* Nobody else changes the tables of hidden views */
  for (const Mview_table &table : view.def.tables)
    if (!table.hidden && !pinned_tables.count({table.db, table.table}))
      return false;
  return true;
}


/** The base tables of the views that cannot be updated without locks */
void Daemon::tables_to_pin(Table_names *tables) const
{
  if (!batch.has_end || !views_loaded)
    return;
  auto add= [&](const View &view)
  {
    if (needs_lock_alone(view) &&
        (!view.def.is_aggregate || position_usable(view)))
      for (const Mview_table &table : view.def.tables)
        if (!table.hidden)
          tables->insert({table.db, table.table});
  };
  for (const View &view : views)
  {
    if (!view.maintained || view.needs_refresh)
      continue;
    if (view.tree.empty())
      add(view);
    for (const View *member : view.tree)
      add(*member);
  }
}


/**
  Does the view have changes that can be applied only with its base tables
  locked
*/
bool Daemon::needs_lock(const View &view) const
{
  bool res= view.tree.empty() && needs_lock_alone(view);
  for (const View *member : view.tree)
    res= res || needs_lock_alone(*member);
  return res;
}


/** As above, for one view of a tree */
bool Daemon::needs_lock_alone(const View &view) const
{
  bool base_table= false;
  for (const Mview_table &table : view.def.tables)
    base_table|= !table.hidden;
  return base_table &&
         (view.def.is_aggregate ? reads_base_tables(view) &&
                                  has_new_rows(view) :
                                  join_needs_pin(view));
}


/**
  The time for which tables may be locked grows by mview_refresh_pin_duty_
  percent of the time that passes, up to what one second gives.

  @param[out] wait_ms  otherwise, how long it takes
*/
bool Daemon::pin_allowed(ulong *wait_ms)
{
  const Clock::time_point now= Clock::now();
  const double rate= sv_pin_duty_percent / 100.0;
  if (pin_budget_started)
    pin_budget_us+= rate * std::chrono::duration<double, std::micro>
                             (now - pin_budget_time).count();
  if (!pin_budget_started || pin_budget_us > 1e6 * rate)
    pin_budget_us= 1e6 * rate;
  pin_budget_started= true;
  pin_budget_time= now;
  *wait_ms= 0;
  if (pin_budget_us >= 0 || rate >= 1)
    return true;
  *wait_ms= (ulong) (-pin_budget_us / rate / 1000) + 1;
  return false;
}


/**
  Take shared read-only metadata locks, as LOCK TABLES ... READ does: they
  are granted when no transaction that changed a table is open, and no change
  starts while they are held.

  A lock is only waited for while no other one is held. So the daemon is
  never a part of a deadlock with a transaction that has changed one of the
  tables and wants to change another one, whose victim could be the user.

  @param wait  false: only if all of them are free now
  @retval true  nothing is locked
*/
bool Daemon::lock_tables(const Table_names &tables, bool wait)
{
  const Clock::time_point until=
    Clock::now() + std::chrono::seconds(sv_pin_lock_wait_timeout);
  const Mview_table_name *first= NULL;          // wait for this one
  for (;;)
  {
    const Mview_table_name *busy= NULL;
    auto request_lock= [&](const Mview_table_name &name, double timeout)
    {
      MDL_request request;
      MDL_REQUEST_INIT(&request, MDL_key::TABLE, name.first.c_str(),
                       name.second.c_str(), MDL_SHARED_READ_ONLY,
                       MDL_EXPLICIT);
      if (timeout > 0 ? thd->mdl_context.acquire_lock(&request, timeout) :
                        thd->mdl_context.try_acquire_lock(&request))
        request.ticket= NULL;
      thd->clear_error();
      if (request.ticket)
        pin_tickets.push_back(request.ticket);
      return request.ticket == NULL;
    };
    if (first)
    {
      const double left=
        std::chrono::duration<double>(until - Clock::now()).count();
      if (left <= 0 || should_stop() || request_lock(*first, left))
        return true;
    }
    for (const Mview_table_name &name : tables)
      if (!busy && &name != first && request_lock(name, 0))
        busy= &name;
    if (!busy)
      return false;
    for (MDL_ticket *ticket : pin_tickets)
      thd->mdl_context.release_lock(ticket);
    pin_tickets.clear();
    if (!wait)
      return true;
    first= busy;
  }
}


/** Lock the tables; the end of the binary log becomes the target */
bool Daemon::acquire_pin(const Table_names &tables, bool wait)
{
  set_state("locking base tables");
  pin_time= Clock::now();
  if (lock_tables(tables, wait))
  {
    if (wait)
    {
      absorb_kill();
      status.pin_failures++;
      pin_budget_us-= std::chrono::duration<double, std::micro>
                        (Clock::now() - pin_time).count();
      log_limited(LOG_NOTE, "pin", "the base tables of materialized views are "
                  "in use and could not be locked for reading, trying again");
    }
    return true;
  }
  status.pins++;
  pinned_tables= tables;
  LOG_INFO end;
  mysql_bin_log.get_current_log(&end);
  target= {file_name(end.log_file_name), end.pos};
  target_set= true;
  limit= 0;
  return false;
}


void Daemon::unlock_tables()
{
  if (pin_tickets.empty())
    return;
  for (MDL_ticket *ticket : pin_tickets)
    thd->mdl_context.release_lock(ticket);
  pin_tickets.clear();
  pinned_tables.clear();
  const double held= std::chrono::duration<double, std::micro>
                       (Clock::now() - pin_time).count();
  status.pin_lock_us+= (ulonglong) held;
  pin_budget_us-= held;
}


void Daemon::release_pin()
{
  target_set= false;
  limit= 0;
  if (snapshot_open)
    end_transaction(false);
  snapshot_open= false;
  snapshot_views.clear();
  unlock_tables();
}


/**
  With the base tables locked: open a transaction with a consistent snapshot
  for the aggregate views that are InnoDB tables of InnoDB tables. It sees
  the tables as they are now, so if there are no other views that need the
  locks they are released.
*/
void Daemon::begin_snapshot()
{
  bool others= false, failed= false;
  Sql_error error;
  snapshot_views.clear();
  for (View &view : views)
  {
    if (!view.maintained || view.needs_refresh || !needs_lock(view))
      continue;
    if (view.def.is_aggregate && view.tree.empty() && view.snapshot_class &&
        !view.no_snapshot)
      snapshot_views.push_back(&view);
    else
      others= true;
  }
  if (snapshot_views.empty())
    return;
  for (View *view : snapshot_views)
    failed= failed || ensure_agg_tables(view, &error);
  failed= failed || end_transaction(true, &error) ||
          exec("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ", &error) ||
          exec("START TRANSACTION WITH CONSISTENT SNAPSHOT", &error);
  /*
    The metadata locks of the views: the snapshot does not see a REFRESH that
    filled one of them after it was opened. A REFRESH that is running changes
    the version of the registry before it releases its lock.
  */
  for (View *view : snapshot_views)
    failed= failed || exec("SELECT 1 FROM " + view->name + " LIMIT 0", &error);
  if (!failed && mview_registry_version == registry_version)
  {
    snapshot_open= true;
    status.snapshots++;
    if (!others)
      unlock_tables();
    return;
  }
  end_transaction(false);
  if (failed)
  {
    for (View *view : snapshot_views)
    {
      view->tmp_ready= false;
      view->no_snapshot= true;
    }
    log_limited(LOG_WARN, "snapshot", "cannot open a consistent snapshot: " +
                error.print());
  }
  snapshot_views.clear();
}


/**
  Apply the batch to the views of the snapshot in its transaction. If
  anything goes wrong it is rolled back, and the views are updated with the
  tables locked, where errors are retried.
*/
Result Daemon::apply_snapshot_views()
{
  bool failed= false;
  Sql_error error;
  std::vector<View*> advanced_views;
  for (View *view : snapshot_views)
  {
    Outcome outcome;
    std::string why;
    bool advanced;
    if ((failed= apply_agg_once(view, false, &error, &outcome, &why,
                                &advanced) || outcome != Outcome::DONE))
      break;
    if (advanced)
      advanced_views.push_back(view);
  }
  failed= failed || end_transaction(true, &error);
  if (failed)
  {
    end_transaction(false);
    for (View *view : snapshot_views)
    {
      view->tmp_ready= false;
      view->no_snapshot= true;
    }
    if (error.code)
      log_limited(LOG_NOTE, "snapshot" + std::to_string(error.code),
                  "materialized views could not be updated in a snapshot, "
                  "trying again with locks: " + error.print() +
                  "; statement: " + last_failed_sql);
  }
  else
    for (View *view : advanced_views)
    {
      view->pos= batch.end;
      view->force_pin= false;
    }
  snapshot_open= false;
  snapshot_views.clear();
  if (!failed)
    return Result::OK;
  return should_stop() ? Result::STOP : Result::REPIN;
}

/* ------------------------------------------------------------------ */
/* The batch and the main loop                                         */
/* ------------------------------------------------------------------ */

/**
  XA COMMIT of a prepared transaction is committed in the storage engines
  after it was written to the binary log and its group commit has ended. It
  has the commit metadata lock of BACKUP until then.

  @retval true  it did not end in time, try again
*/
bool Daemon::wait_for_xa_commits()
{
  MDL_request request;
  MDL_REQUEST_INIT(&request, MDL_key::BACKUP, "", "", MDL_BACKUP_WAIT_COMMIT,
                   MDL_EXPLICIT);
  const bool failed= thd->mdl_context.acquire_lock(&request, 2.0);
  if (!failed)
    thd->mdl_context.release_lock(request.ticket);
  thd->clear_error();
  absorb_kill();
  return failed;
}


/**
  Apply the batch to one view.
  @param allow_defer  a view that needs locked tables may wait
  @param[out] waits   it waits
*/
Result Daemon::apply_view(View *view, bool allow_defer, bool *waits)
{
  bool refresh= batch.changes.refresh_all;
  auto look= [&](const View &member)
  {
    for (const Mview_table &table : member.def.tables)
    {
      auto it= batch.changes.refresh_tables.find({table.db, table.table});
      refresh|= it != batch.changes.refresh_tables.end() &&
                !is_filled_after(member.def, it->second);
    }
  };
  look(*view);
  for (const View *member : view->tree)
    look(*member);
  if (view->needs_refresh)
    return refresh_view(view, "it was not followed until now");
  if (refresh && !is_refreshed(*view))
    return refresh_view(view, "a base table changed in a way that the binary "
                        "log does not describe by rows");
  if (!batch.has_end)
    return Result::OK;
  if (!view->tree.empty())
    return apply_tree(view, allow_defer, waits);
  return view->def.is_aggregate ? apply_agg_view(view, allow_defer, waits) :
                                  apply_join_view(view, allow_defer, waits);
}


/**
  Apply the batch to every maintained view and save the position.

  @param allow_defer  views that need locked base tables may wait: then the
                      batch stays, and more is read into it
*/
Result Daemon::apply_batch(bool allow_defer)
{
  set_state("applying changes");
  status.caught_up= false;
  if (batch.reload || !views_loaded ||
      mview_registry_version != registry_version)
  {
    /* Not with locks: the views may be others now */
    const bool pinned= !pin_tickets.empty() || snapshot_open;
    release_pin();
    if (pinned)
      return Result::RESTART;
    if (load_views())
    {
      pause(1000);
      return should_stop() ? Result::STOP : Result::RESTART;
    }
    batch.reload= false;
  }
  while (batch.xa_commit)
  {
    if (should_stop())
      return Result::STOP;
    batch.xa_commit= wait_for_xa_commits();
  }

  load_index_files();
  /* The views of the snapshot first: its transaction is open */
  if (snapshot_open)
  {
    const Result result= apply_snapshot_views();
    if (result != Result::OK)
      return result;
  }
  /* Then those that need the locks */
  std::vector<View*> order;
  size_t locked_views= 0;
  for (View &view : views)
  {
    if (!view.maintained && !view.needs_refresh)
      continue;
    if (!pin_tickets.empty() && needs_lock(view))
      order.insert(order.begin() + locked_views++, &view);
    else
      order.push_back(&view);
  }

  bool waiting= false;
  for (size_t i= 0; i < order.size(); i++)
  {
    if (i == locked_views)
      unlock_tables();
    if (should_stop())
      return Result::STOP;
    if (!sv_enabled)
      return Result::RESTART;
    const Result result= apply_view(order[i], allow_defer, &waiting);
    if (result != Result::OK && result != Result::FAILED)
      return result;
  }
  deferred= waiting;
  if (deferred)
    return Result::OK;

  /* Every view has everything up to the end of the batch */
  if (batch.has_end)
  {
    saved= batch.end;
    saved_created= file_created;
  }
  save_state();
  publish_applied();
  if (batch.transactions)
    status.batches++;
  status.transactions+= batch.transactions;
  status.rows+= batch.changes.rows;
  status.last_applied= status.last_read.load();
  if (status.last_applied >= serving_since)
    set_serving(true);
  clear_batch();
  return Result::OK;
}


void Daemon::run(void *stack_base)
{
  set_state("waiting for the server to start");
  while (!should_stop() && !mysqld_server_started)
    my_sleep(50000);
  if (should_stop() || create_session(stack_base))
  {
    set_state("stopped");
    return;
  }
  load_state();
  {
    /* The plugin may have been installed before */
    std::lock_guard<std::mutex> guard(status.mutex);
    status.applied_file.clear();
    status.read_file.clear();
  }
  status.applied_pos= status.read_pos= 0;
  serving_since= my_time(0);
  log_message(LOG_NOTE, "started");

  uint restarts= 0;
  size_t waiting_rows= 0, waiting_requests= 0;
  while (!should_stop())
  {
    absorb_kill();
    if (!sv_enabled)
    {
      set_state("paused");
      set_serving(false);
      pause(200);
      continue;
    }
    if (check_requirements())
    {
      close_reader();
      set_serving(false);
      pause(1000);
      continue;
    }
    if (file < 0 && init_position())
    {
      pause(1000);
      continue;
    }
    if (!views_loaded || (mview_registry_version != registry_version &&
                          !batch.has_work()))
    {
      if (load_views())
      {
        pause(1000);
        continue;
      }
      clean_start= true;                        // it was considered
    }

    bool refresh_pending= false;
    for (const View &view : views)
      refresh_pending|= view.needs_refresh;

    std::string why;
    bool read_failed= false;
    if (batch.has_work() || !refresh_pending)
    {
      const Read result= read_batch(&why);
      if (result == Read::STOP)
        break;
      read_failed= result == Read::FAILED;
      if (result == Read::IDLE && !batch.has_work())
      {
        /* Move on over transactions that change no table of a view */
        if (batch.has_end && !in_trx && !(batch.end == saved))
        {
          saved= batch.end;
          saved_created= file_created;
          state_dirty= true;
          clear_batch();
        }
        if (state_dirty && Clock::now() - last_save > std::chrono::seconds(1))
          save_state();
        publish_applied();
        set_serving(true);
        /* The positions of aggregate views follow to the next file */
        bool behind= false;
        for (const View &view : views)
        {
          behind|= view.maintained && view.def.is_aggregate &&
                   view.pos.file != saved.file;
          for (const View *member : view.tree)
            behind|= view.maintained && member->def.is_aggregate &&
                     member->pos.file != saved.file;
        }
        if (!behind)
          continue;
        batch.end= saved;
        batch.has_end= true;
      }
    }

    /*
      Views that are computed from their base tables: lock the tables, not
      more often than is allowed, read up to the end of the binary log, and
      apply everything. Until then the other views get what was read.
      Without the allowance the locks are taken if the tables are free: then
      nobody waits for them.
    */
    bool pinned= false;
    ulong wait_ms= 0;
    if (!read_failed && batch.has_work() && !batch.reload &&
        !batch.xa_commit && mview_registry_version == registry_version)
    {
      Table_names tables;
      load_index_files();
      tables_to_pin(&tables);
      if (!tables.empty() && !acquire_pin(tables, pin_allowed(&wait_ms)))
      {
        begin_snapshot();
        const Read result= read_batch(&why);
        if (result == Read::STOP)
          break;
        read_failed= result == Read::FAILED;
        pinned= result == Read::BATCH && !in_trx && batch.has_end &&
                batch.end == target;
        if (!pinned)
          release_pin();
      }
    }
    if (read_failed)
    {
      log_limited(LOG_WARN, "read", why);
      if (reset_count != mysql_bin_log.get_reset_master_count() ||
          ++read_failures > 3)
        lost_position(why);
      else
      {
        /* Read again from the end of the last transaction */
        const Position from= batch.has_end ? batch.end : saved;
        const uint failures= read_failures;
        if (open_reader(from.file, from.pos, &why))
          lost_position(why);
        else
        {
          read_failures= failures;
          pause(200);
        }
      }
      continue;
    }

    /* Views that wait are not helped by another pass without locks */
    Result result= Result::OK;
    if (pinned || refresh_pending || !deferred || batch.reload ||
        mview_registry_version != registry_version ||
        batch.changes.rows != waiting_rows ||
        batch.changes.requests != waiting_requests)
    {
      result= apply_batch(!pinned);
      release_pin();
      waiting_rows= batch.changes.rows;
      waiting_requests= batch.changes.requests;
    }
    if (result == Result::STOP)
      break;
    if (result != Result::OK)
    {
      deferred= false;
      if (result == Result::RESTART || ++restarts > 3)
        pause(MY_MIN(10UL * ++restarts, 1000UL));
      continue;
    }
    restarts= 0;
    if (deferred)
    {
      /* Until the locks are allowed again */
      set_state("waiting for locks on base tables");
      pin_allowed(&wait_ms);
      pause(MY_MIN(MY_MAX(wait_ms, 5UL), sv_idle_wait_timeout));
    }
  }

  set_state("stopping");
  set_serving(false);
  mview_set_applied_position("", 0, reset_count);
  thd->reset_killed();
  release_pin();
  end_transaction(false);
  /* What is in the batch is read again after the restart */
  save_state(!torn);
  close_reader();
  log_message(LOG_NOTE, "stopped");
  destroy_session();
  set_state("stopped");
}

} // namespace mview_refresh

/* ------------------------------------------------------------------ */
/* The plugin                                                          */
/* ------------------------------------------------------------------ */

using namespace mview_refresh;

static pthread_t daemon_thread;
static bool thread_started= false;

static void *daemon_main(void *)
{
  if (my_thread_init())
    return NULL;
  {
    Daemon daemon;
    daemon.run(__builtin_frame_address(0));
  }
  my_thread_end();
  return NULL;
}


static int mview_refresh_init(void *)
{
  if (opt_bootstrap)
    return 0;
  stop_requested= false;
  set_state("starting");
  if (mysql_thread_create(0, &daemon_thread, NULL, daemon_main, NULL))
  {
    sql_print_error("MVIEW_REFRESH: cannot create the thread");
    return 1;
  }
  thread_started= true;
  mview_maintainer_running= true;
  return 0;
}


static int mview_refresh_deinit(void *)
{
  if (!thread_started)
    return 0;
  mview_maintainer_running= false;
  stop_requested= true;
  {
    std::lock_guard<std::mutex> guard(session_mutex);
    if (session)
      session->awake(KILL_CONNECTION);
  }
  pthread_join(daemon_thread, NULL);
  thread_started= false;
  return 0;
}


static struct st_mysql_daemon mview_refresh_plugin=
{ MYSQL_DAEMON_INTERFACE_VERSION };

maria_declare_plugin(mview_refresh)
{
  MYSQL_DAEMON_PLUGIN,
  &mview_refresh_plugin,
  "MVIEW_REFRESH",
  "Justin Swanhart and contributors",
  "Maintains SYNCHRONOUS materialized views from the binary log",
  PLUGIN_LICENSE_GPL,
  mview_refresh_init,
  mview_refresh_deinit,
  0x0100,
  status_variables,
  daemon_variables,
  "1.0",
  MariaDB_PLUGIN_MATURITY_ALPHA
}
maria_declare_plugin_end;
