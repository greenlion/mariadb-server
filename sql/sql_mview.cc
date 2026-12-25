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

/**
  @file sql/sql_mview.cc

  CREATE / DROP / REFRESH / ALTER / SHOW CREATE MATERIALIZED VIEW, ported
  from WarpSQL.

  A materialized view is a base table. The statements analyse the definition
  with the resolver, and then create, fill and drop the table with internally
  generated SQL statements that are executed in the session (Ed_connection)
  with the binary log turned off; the original statement is what is written
  to the binary log, so a replica builds the view from its own data.
*/

#include "mariadb.h"
#include "sql_priv.h"
#include "sql_class.h"
#include "sql_mview.h"
#include "sql_base.h"
#include "sql_cte.h"
#include "sql_db.h"
#include "sql_parse.h"
#include "sql_prepare.h"
#include "sql_select.h"
#include "sql_show.h"
#include "sql_table.h"
#include "sql_view.h"
#include "sql_acl.h"
#include "debug_sync.h"
#include "discover.h"
#include "slave.h"
#include "log.h"
#include "rpl_rli.h"
#include "table_cache.h"
#include "transaction.h"
#include "tztime.h"
#include "unireg.h"
#include <algorithm>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <shared_mutex>

/** Prefix of every internal column / index name */
#define MVIEW_INTERNAL_PREFIX "mv$"
/** Makes the name of the binlog position table from the name of the view */
#define MVIEW_STATE_SUFFIX "$mv_state"
/** Makes the names of the hidden views, with a number */
#define MVIEW_HIDDEN_SUFFIX "$mv_d"

std::atomic<uint64_t> mview_registry_version{1};
std::atomic<bool> mview_maintainer_running{false};
std::atomic<uint64_t> mview_maintained_version{1};

/**
  The names of the materialized views, for mview_load_all(). It scans the
  data directory once; after that CREATE adds the new names. A name whose
  table is gone is removed when the views are loaded.
*/
static struct
{
  std::mutex mutex;
  bool scanned= false;
  std::set<Mview_table_name> names;
} mview_names;

namespace {

typedef std::vector<std::string> String_vector;
typedef std::vector<const Field*> Field_vector;

/* ------------------------------------------------------------------ */
/* Names and errors                                                    */
/* ------------------------------------------------------------------ */

std::string to_std(const LEX_CSTRING &str)
{
  return str.str ? std::string(str.str, str.length) : std::string();
}

LEX_CSTRING to_lex(const std::string &str)
{
  return {str.data(), str.size()};
}

std::string quote(const std::string &name)
{
  std::string res= "`";
  for (char c : name)
  {
    if (c == '`')
      res.push_back('`');
    res.push_back(c);
  }
  res.push_back('`');
  return res;
}

std::string qualified(const std::string &db, const std::string &name)
{
  return quote(db) + "." + quote(name);
}

std::string string_literal(const std::string &text)
{
  std::string res= "'";
  for (char c : text)
  {
    if (c == '\'' || c == '\\')
      res.push_back('\\');
    res.push_back(c);
  }
  res.push_back('\'');
  return res;
}

/** Empty if the name of the view is too long to have a state table */
std::string state_table_name(const std::string &view)
{
  std::string name= view + MVIEW_STATE_SUFFIX;
  if (system_charset_info->numchars(name.data(), name.data() + name.size()) >
      NAME_CHAR_LEN)
    name.clear();
  return name;
}

bool unsupported(const char *what)
{
  my_error(ER_MVIEW_UNSUPPORTED_DEFINITION, MYF(0), what);
  return true;
}

bool unsupported_table(const TABLE_LIST *tl, const char *why)
{
  my_error(ER_MVIEW_UNSUPPORTED_TABLE, MYF(0), tl->db.str ? tl->db.str : "",
           tl->table_name.str ? tl->table_name.str : tl->alias.str, why);
  return true;
}

bool table_exists(THD *thd, const LEX_CSTRING &db, const LEX_CSTRING &name)
{
  return ha_table_exists(thd, &db, &name, NULL, NULL, NULL, 0);
}

bool not_a_mview(const LEX_CSTRING &db, const LEX_CSTRING &name)
{
  my_error(ER_MVIEW_NOT_A_MVIEW, MYF(0), db.str, name.str);
  return true;
}

/* ------------------------------------------------------------------ */
/* The serialized definition                                           */
/* ------------------------------------------------------------------ */

/*
  A record is a sequence of fields: a one letter tag, the length of the
  value in decimal, ':' and the value. A list is a repeated tag, a nested
  record is a value. A reader skips the tags that it doesn't know.
*/
void put(std::string *out, char tag, const std::string &value)
{
  out->push_back(tag);
  out->append(std::to_string(value.size()));
  out->push_back(':');
  out->append(value);
}

void put(std::string *out, char tag, const String_vector &values)
{
  for (const std::string &value : values)
    put(out, tag, value);
}

void put_num(std::string *out, char tag, longlong value)
{
  put(out, tag, std::to_string(value));
}

class Record_reader
{
  const char *m_pos, *m_end;
public:
  char tag= 0;
  std::string value;
  bool error= false;
  explicit Record_reader(const char *str, size_t length)
   :m_pos(str), m_end(str + length)
  {}
  explicit Record_reader(const std::string &record)
   :Record_reader(record.data(), record.size())
  {}
  bool next()
  {
    if (m_pos == m_end)
      return false;
    tag= *m_pos++;
    size_t length= 0;
    const char *start= m_pos;
    for ( ; m_pos < m_end && my_isdigit(&my_charset_latin1, *m_pos); m_pos++)
    {
      length= length * 10 + (*m_pos - '0');
      if (length > FRM_MAX_SIZE)
        break;
    }
    if (m_pos == start || m_pos == m_end || *m_pos != ':' ||
        length > (size_t) (m_end - m_pos - 1))
    {
      error= true;
      return false;
    }
    value.assign(m_pos + 1, length);
    m_pos+= 1 + length;
    return true;
  }
  longlong num() const { return strtoll(value.c_str(), NULL, 10); }
};

std::string serialize(const Mview_def &def)
{
  std::string out;
  put(&out, 'E', def.engine);
  put(&out, 'D', def.definition);
  put(&out, 'U', def.user_columns);
  put_num(&out, 'A', def.is_aggregate);
  put_num(&out, 'Z', def.time_zone_dependent);
  for (const Mview_table &table : def.tables)
  {
    std::string rec;
    put(&rec, 'd', table.db);
    put(&rec, 't', table.table);
    put(&rec, 'a', table.alias);
    put_num(&rec, 'k', (int) table.key_kind);
    put_num(&rec, 'n', table.null_supplying);
    put_num(&rec, 'h', table.hidden);
    put(&rec, 'p', table.pk_columns);
    put(&rec, 'c', table.key_columns);
    put(&rec, 'r', table.ref_columns);
    put(&out, 'T', rec);
  }
  put_num(&out, 'R', def.root);
  put(&out, 'F', def.from_sql);
  put(&out, 'P', def.from_template);
  put(&out, 'W', def.where_sql);
  put(&out, 'L', def.detail_columns);
  put(&out, 'S', def.detail_select);
  put_num(&out, 'I', def.delta_capable);
  put(&out, 'G', def.group_exprs);
  put(&out, 'V', def.view_group_columns);
  put(&out, 'C', def.count_column);
  for (const Mview_agg_state &state : def.states)
  {
    std::string rec;
    put_num(&rec, 'k', state.kind);
    put(&rec, 'c', state.column);
    put(&rec, 'a', state.arg_sql);
    put(&rec, 'f', state.full_sql);
    put_num(&rec, 'n', state.count_state);
    put(&out, 'M', rec);
  }
  put(&out, 'N', def.state_name);
  if (!def.owner.empty())
    put(&out, 'O', def.owner);
  if (!def.hidden_views.empty())
  {
    put(&out, 'H', def.hidden_views);
    put(&out, 'Q', def.query_text);
    put(&out, 'B', def.query_db);
    put(&out, 'Y', def.query_settings);
  }
  return out;
}

/* The space for the position and the name of the file */
#define MVIEW_FILLED_SIZE 128
#define MVIEW_FILLED_TAG "X128:"

/**
  The field with filled_file and filled_pos. Its size does not depend on the
  values, so that store_frm_header() can overwrite it.
*/
std::string serialize_filled(const Mview_def &def)
{
  uchar value[MVIEW_FILLED_SIZE]= {0};
  if (def.filled_file.size() < sizeof(value) - 8)      // else it is not known
  {
    int8store(value, def.filled_pos);
    memcpy(value + 8, def.filled_file.data(), def.filled_file.size());
  }
  return MVIEW_FILLED_TAG + std::string((const char*) value, sizeof(value));
}

bool deserialize_table(const std::string &record, Mview_table *table)
{
  Record_reader r(record);
  while (r.next())
  {
    switch (r.tag) {
    case 'd': table->db= r.value; break;
    case 't': table->table= r.value; break;
    case 'a': table->alias= r.value; break;
    case 'k': table->key_kind= (Mview_key_kind) r.num(); break;
    case 'n': table->null_supplying= r.num(); break;
    case 'h': table->hidden= r.num(); break;
    case 'p': table->pk_columns.push_back(r.value); break;
    case 'c': table->key_columns.push_back(r.value); break;
    case 'r': table->ref_columns.push_back(r.value); break;
    }
  }
  return r.error;
}

bool deserialize_state(const std::string &record, Mview_agg_state *state)
{
  Record_reader r(record);
  while (r.next())
  {
    switch (r.tag) {
    case 'k': state->kind= (Mview_agg_state::Kind) r.num(); break;
    case 'c': state->column= r.value; break;
    case 'a': state->arg_sql= r.value; break;
    case 'f': state->full_sql= r.value; break;
    case 'n': state->count_state= (int) r.num(); break;
    }
  }
  return r.error;
}

bool deserialize(const char *str, size_t length, Mview_def *def)
{
  Record_reader r(str, length);
  while (r.next())
  {
    switch (r.tag) {
    case 'X':
      if (r.value.size() == MVIEW_FILLED_SIZE)
      {
        def->filled_pos= uint8korr(r.value.data());
        def->filled_file= r.value.c_str() + 8;
      }
      break;
    case 'E': def->engine= r.value; break;
    case 'D': def->definition= r.value; break;
    case 'U': def->user_columns.push_back(r.value); break;
    case 'A': def->is_aggregate= r.num(); break;
    case 'Z': def->time_zone_dependent= r.num(); break;
    case 'T':
      def->tables.emplace_back();
      if (deserialize_table(r.value, &def->tables.back()))
        return true;
      break;
    case 'R': def->root= (unsigned) r.num(); break;
    case 'F': def->from_sql= r.value; break;
    case 'P': def->from_template= r.value; break;
    case 'W': def->where_sql= r.value; break;
    case 'L': def->detail_columns= r.value; break;
    case 'S': def->detail_select= r.value; break;
    case 'I': def->delta_capable= r.num(); break;
    case 'G': def->group_exprs.push_back(r.value); break;
    case 'V': def->view_group_columns.push_back(r.value); break;
    case 'C': def->count_column= r.value; break;
    case 'M':
      def->states.emplace_back();
      if (deserialize_state(r.value, &def->states.back()))
        return true;
      break;
    case 'N': def->state_name= r.value; break;
    case 'O': def->owner= r.value; break;
    case 'H': def->hidden_views.push_back(r.value); break;
    case 'Q': def->query_text= r.value; break;
    case 'B': def->query_db= r.value; break;
    case 'Y': def->query_settings= r.value; break;
    }
  }
  return r.error || def->definition.empty() || def->tables.empty() ||
         def->root >= def->tables.size() || def->from_sql.empty() ||
         def->group_exprs.size() != def->view_group_columns.size();
}

/* ------------------------------------------------------------------ */
/* The .frm file                                                       */
/* ------------------------------------------------------------------ */

void store_header(uchar *to, Mview_table_kind kind, const Mview_def &def)
{
  to[0]= (uchar) kind;
  to[1]= MVIEW_FRM_FORMAT;
  to[2]= (uchar) def.refresh_mode;
  to[3]= def.unfilled ? MVIEW_FRM_FLAG_UNFILLED : 0;
  int8store(to + 4, def.epoch);
}

/** The value of EXTRA2_MVIEW for a new table */
std::string frm_value(Mview_table_kind kind, const Mview_def &def)
{
  uchar header[MVIEW_FRM_HEADER_SIZE];
  store_header(header, kind, def);
  std::string res((const char*) header, sizeof(header));
  if (kind == MVIEW_VIEW_TABLE)
    res+= serialize_filled(def) + serialize(def);
  return res;
}

/**
  The header in the image of a .frm file; NULL if there is none
  @param[out] value_length  of the header and what follows it
*/
uchar *find_frm_header(uchar *frm, size_t length, size_t *value_length)
{
  if (length < FRM_HEADER_SIZE || !is_binary_frm_header(frm))
    return NULL;
  const uchar *pos= frm + FRM_HEADER_SIZE;
  const uchar *end= pos + uint2korr(frm + 4);
  if (end > frm + length || *pos == '/')
    return NULL;
  while (pos + 3 <= end)
  {
    uchar type= *pos++;
    size_t len= extra2_read_len(&pos, end);
    if (!len || pos + len > end)
      return NULL;
    *value_length= len;
    if (type == EXTRA2_MVIEW)
      return len < MVIEW_FRM_HEADER_SIZE ? NULL : const_cast<uchar*>(pos);
    pos+= len;
  }
  return NULL;
}

/**
  Store the refresh mode, the flags, the epoch and the position of the fill of
  a view. The caller has an exclusive metadata lock on the table.

  The file is replaced with a rename: after a crash it is the old or the new
  one. The size of these is fixed, nothing else in the file moves.
*/
bool store_frm_header(THD *thd, const Mview_def &def)
{
  char path[FN_REFLEN + 1], file[FN_REFLEN + 1], tmp_file[FN_REFLEN + 1];
  const uchar *frm;
  size_t length, value_length;
  DBUG_ENTER("store_frm_header");

  build_table_filename(path, sizeof(path) - 1, def.db.c_str(),
                       def.name.c_str(), "", 0);
  strxnmov(file, sizeof(file) - 1, path, reg_ext, NullS);
  char tmp_name[60];
  my_snprintf(tmp_name, sizeof(tmp_name), "%s-mview-%lx-%llx", tmp_file_prefix,
              current_pid, (ulonglong) thd->thread_id);
  build_table_filename(tmp_file, sizeof(tmp_file) - 1, def.db.c_str(),
                       tmp_name, reg_ext, FN_IS_TMP);

  if (readfrm(path, &frm, &length))
  {
    my_error(ER_NO_SUCH_TABLE, MYF(0), def.db.c_str(), def.name.c_str());
    DBUG_RETURN(true);
  }
  bool res= true;
  if (uchar *header= find_frm_header(const_cast<uchar*>(frm), length,
                                     &value_length))
  {
    store_header(header, MVIEW_VIEW_TABLE, def);
    const std::string filled= serialize_filled(def);
    uchar *fields= header + MVIEW_FRM_HEADER_SIZE;
    if (value_length >= MVIEW_FRM_HEADER_SIZE + filled.size() &&
        !memcmp(fields, STRING_WITH_LEN(MVIEW_FILLED_TAG)))
      memcpy(fields, filled.data(), filled.size());
    if (!writefile(tmp_file, def.db.c_str(), def.name.c_str(), false, frm,
                   length))
    {
      res= mysql_file_rename(key_file_frm, tmp_file, file, MYF(MY_WME)) ||
           (opt_sync_frm && my_sync_dir_by_file(file, MYF(MY_WME)));
      if (res)
        mysql_file_delete(key_file_frm, tmp_file, MYF(0));
    }
  }
  else
    my_error(ER_MVIEW_BAD_METADATA, MYF(0), def.db.c_str(), def.name.c_str(),
             "no metadata in the .frm file");
  my_free(const_cast<uchar*>(frm));

  tdc_remove_table(thd, def.db.c_str(), def.name.c_str());
  DBUG_RETURN(res);
}

/**
  Read the definition of a view. The caller has a metadata lock on it.
  @param[out] kind, reason  may be NULL
  @retval true  it isn't a view or can't be read (not reported)
*/
bool read_definition(THD *thd, TABLE_LIST *view, Mview_def *def,
                     Mview_table_kind *kind, std::string *reason)
{
  TABLE_LIST tl;
  tl.init_one_table(&view->db, &view->table_name, NULL, TL_READ);
  bool res= true;
  std::string ignored;

  Dummy_error_handler error_handler;
  thd->push_internal_handler(&error_handler);
  if (TABLE_SHARE *share= tdc_acquire_share(thd, &tl, GTS_TABLE))
  {
    if (kind)
      *kind= (Mview_table_kind) share->mview_kind;
    res= mview_def_from_share(share, def, reason ? reason : &ignored);
    tdc_release_share(share);
  }
  thd->pop_internal_handler();
  return res;
}

/** As above; the error is reported */
bool load_definition(THD *thd, TABLE_LIST *view, Mview_def *def)
{
  Mview_table_kind kind= MVIEW_NOT_A_MVIEW;
  std::string reason;
  const bool res= read_definition(thd, view, def, &kind, &reason);
  if (kind != MVIEW_VIEW_TABLE)
    return not_a_mview(view->db, view->table_name);
  if (res)
    my_error(ER_MVIEW_BAD_METADATA, MYF(0), view->db.str,
             view->table_name.str, reason.c_str());
  return res;
}

uint64_t next_epoch(uint64_t previous)
{
  const uint64_t now= my_hrtime().val;
  return now > previous ? now : previous + 1;
}

/* ------------------------------------------------------------------ */
/* Metadata locks                                                      */
/* ------------------------------------------------------------------ */

/**
  Metadata locks held for the whole statement: exclusive locks on the tables
  of the view, shared read-only locks on the base tables while the view is
  filled. They have explicit duration: the internal statements commit and
  release the transactional locks of the session.
*/
class Mview_locks
{
  THD *m_thd;
  std::vector<MDL_ticket*> m_tickets;
  std::vector<MDL_request*> m_requests;
  bool m_ddl= false;

  void add(MDL_key::enum_mdl_namespace space, const char *db,
           const char *name, enum_mdl_type type)
  {
    for (MDL_request *r : m_requests)
    {
      if (r->key.mdl_namespace() == space && !strcmp(r->key.db_name(), db) &&
          !strcmp(r->key.name(), name))
        return;
    }
    if (MDL_request *r= new (m_thd->mem_root) MDL_request)
    {
      MDL_REQUEST_INIT(r, space, db, name, type, MDL_EXPLICIT);
      m_requests.push_back(r);
    }
  }
public:
  explicit Mview_locks(THD *thd) :m_thd(thd) {}
  ~Mview_locks()
  {
    for (MDL_ticket *ticket : m_tickets)
      m_thd->mdl_context.release_lock(ticket);
  }

  /** A table that the statement creates, changes or drops */
  void add_exclusive(const char *db, const char *name)
  {
    m_ddl= true;
    add(MDL_key::SCHEMA, db, "", MDL_INTENTION_EXCLUSIVE);
    add(MDL_key::TABLE, db, name, MDL_EXCLUSIVE);
  }
  void add_view(const char *db, const char *name)
  {
    add_exclusive(db, name);
    const std::string state= state_table_name(name);
    if (!state.empty())
      add_exclusive(db, state.c_str());
  }
  /** A table that must not change */
  void add_read_only(const char *db, const char *name)
  {
    add(MDL_key::TABLE, db, name, MDL_SHARED_READ_ONLY);
  }

  /** Acquire what was added, in one order for all statements */
  bool lock()
  {
    const double timeout= (double) m_thd->variables.lock_wait_timeout;
    if (m_ddl)
    {
      /* As lock_table_names(): BACKUP before the tables */
      MDL_request backup;
      MDL_REQUEST_INIT(&backup, MDL_key::BACKUP, "", "", MDL_BACKUP_DDL,
                       MDL_EXPLICIT);
      if (m_thd->has_read_only_protection() ||
          m_thd->mdl_context.acquire_lock(&backup, timeout))
        return true;
      m_tickets.push_back(backup.ticket);
      m_ddl= false;
    }
    /*
      In the order of MDL_context::acquire_locks(), which would leave the
      explicit locks it has when it fails.
    */
    std::sort(m_requests.begin(), m_requests.end(),
              [](const MDL_request *a, const MDL_request *b)
              { return a->key.cmp(&b->key) < 0; });
    for (MDL_request *r : m_requests)
    {
      if (m_thd->mdl_context.acquire_lock(r, timeout))
        return true;
      m_tickets.push_back(r->ticket);
    }
    m_requests.clear();
    return false;
  }
};

/* ------------------------------------------------------------------ */
/* Internal statements                                                 */
/* ------------------------------------------------------------------ */

/** The internal statements send nothing to the client */
class Protocol_mview final :public Protocol_text
{
public:
  explicit Protocol_mview(THD *thd_arg) :Protocol_text(thd_arg) {}
  bool write() override { return false; }
  bool send_result_set_metadata(List<Item> *, uint) override { return false; }
  enum enum_protocol_type type() override { return PROTOCOL_DISCARD; }
protected:
  bool send_ok(uint, uint, ulonglong, ulonglong, const char *) override
  { return false; }
  bool send_eof(uint, uint) override { return false; }
  bool send_error(uint, const char *, const char *) override { return false; }
};


/**
  The environment of the internal statements: the session may change the
  tables of materialized views, has all the privileges, does not write to
  the binary log, does not commit by itself, and parses the generated SQL the
  way it was printed (sql_mode='', utf8mb4).

  The rows of a view are computed in UTC: only in a time zone without
  daylight saving time is every date and time one point in time.
*/
class Internal_session
{
  THD *m_thd;
  const bool m_maintenance;
  Security_context *m_sctx;
  const sql_mode_t m_sql_mode;
  const ulonglong m_option_bits;
  const uint m_autocommit;
  CHARSET_INFO *m_cs_client, *m_cs_results, *m_cl_connection;
  const ha_rows m_select_limit;
  Time_zone *m_time_zone;
  sp_rcontext *m_spcont;
#ifdef HAVE_REPLICATION
  bool m_gtid_pending= false;
#endif
public:
  explicit Internal_session(THD *thd)
   :m_thd(thd), m_maintenance(thd->mview_maintenance),
    m_sctx(thd->security_ctx),
    m_sql_mode(thd->variables.sql_mode),
    m_option_bits(thd->variables.option_bits),
    m_autocommit(thd->server_status & SERVER_STATUS_AUTOCOMMIT),
    m_cs_client(thd->variables.character_set_client),
    m_cs_results(thd->variables.character_set_results),
    m_cl_connection(thd->variables.collation_connection),
    m_select_limit(thd->variables.select_limit),
    m_time_zone(thd->variables.time_zone),
    m_spcont(thd->spcont)
  {
    /*
      It is still the session of the user: they see it in the process list,
      and can KILL it without the privilege for the sessions of others.
    */
    thd->mview_security_ctx= thd->main_security_ctx;
    thd->mview_security_ctx.master_access= access_t(ALL_KNOWN_ACL);
    thd->mview_security_ctx.password_expired= false;
    thd->security_ctx= &thd->mview_security_ctx;
    thd->mview_maintenance= true;
    thd->variables.sql_mode= 0;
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
    /* They are not statements of the stored procedure that we may be in */
    thd->spcont= NULL;
#ifdef HAVE_REPLICATION
    /*
      The GTID of the statement is recorded with the statement, not with the
      commits of the internal statements.
    */
    if (thd->rgi_slave)
    {
      m_gtid_pending= thd->rgi_slave->gtid_pending;
      thd->rgi_slave->gtid_pending= false;
    }
#endif
  }

  ~Internal_session()
  {
#ifdef HAVE_REPLICATION
    if (m_thd->rgi_slave)
      m_thd->rgi_slave->gtid_pending= m_gtid_pending;
#endif
    m_thd->spcont= m_spcont;
    m_thd->variables.time_zone= m_time_zone;
    m_thd->variables.select_limit= m_select_limit;
    m_thd->variables.character_set_client= m_cs_client;
    m_thd->variables.character_set_results= m_cs_results;
    m_thd->variables.collation_connection= m_cl_connection;
    m_thd->update_charset();
    m_thd->server_status|= m_autocommit;
    m_thd->variables.option_bits= m_option_bits;
    m_thd->variables.sql_mode= m_sql_mode;
    m_thd->mview_maintenance= m_maintenance;
    m_thd->security_ctx= m_sctx;
  }

  /**
    Execute a statement.
    @param report  its error becomes the error of the session
  */
  bool run(const std::string &sql, bool report= true)
  {
    if (m_thd->killed)
    {
      if (report)
        m_thd->send_kill_message();
      return true;
    }
    LEX_STRING text;
    if (!(text.str= m_thd->strmake(sql.data(), sql.size())))
      return true;
    text.length= sql.size();
    Protocol_mview protocol(m_thd);
    Ed_connection connection(m_thd);
    /* The text of the statement is what goes to the binary log at the end */
    const CSET_STRING query= m_thd->query_string;
    const bool res= connection.execute_direct(&protocol, text);
    m_thd->set_query(query);
    if (!res)
      return false;
    if (report && !m_thd->is_error())
    {
      if (connection.is_error())
        my_message(connection.get_last_errno(), connection.get_last_error(),
                   MYF(0));
      else if (m_thd->killed)
        m_thd->send_kill_message();
      else
        my_error(ER_UNKNOWN_ERROR, MYF(0));
    }
    return true;
  }

  /** CREATE TABLE of a table of a materialized view */
  bool create_table(const std::string &sql, Mview_table_kind kind,
                    const Mview_def &def, bool report= true)
  {
    const std::string value= frm_value(kind, def);
    m_thd->mview_create_def= {(const uchar*) value.data(), value.size()};
    const bool res= run(sql, report);
    m_thd->mview_create_def= {NULL, 0};
    return res;
  }

  /** End the transaction of the internal statements */
  bool end(bool failed)
  {
    if (!failed)
      failed= trans_commit_stmt(m_thd) || trans_commit(m_thd);
    if (failed)
    {
      trans_rollback_stmt(m_thd);
      trans_rollback(m_thd);
    }
    m_thd->release_transactional_locks();
    return failed;
  }
};

/* ------------------------------------------------------------------ */
/* Checks of the definition                                            */
/* ------------------------------------------------------------------ */

/** What the checks of the select learn about its shape */
struct Mview_analysis
{
  bool has_aggregates= false;
  bool is_aggregate= false;
  bool time_zone_dependent= false;
  /// GROUP BY, or the select list of SELECT DISTINCT
  std::vector<Item*> group_items;
};

/** What CREATE needs besides the Mview_def */
struct Mview_build
{
  String_vector column_definitions;
  String_vector index_definitions;
};

/** The hidden view whose table this is; NULL if it is another table */
const Mview_def *find_hidden_view(const std::deque<Mview_def> &hidden_views,
                                  const TABLE_LIST *tl)
{
  for (const Mview_def &def : hidden_views)
  {
    if (tl->table_name.length == def.name.size() &&
        tl->db.length == def.db.size() && def.name == tl->table_name.str &&
        def.db == tl->db.str)
      return &def;
  }
  return NULL;
}

/**
  Checks of the definition, or of a common table expression or derived table
  of it, that need only the parse tree
*/
bool check_parsed_query(SELECT_LEX_UNIT *unit)
{
  SELECT_LEX *sl= unit->first_select();

  if (unit->is_unit_op() || sl->next_select())
    return unsupported("set operations (UNION, INTERSECT, EXCEPT)");
  if (sl->tvc)
    return unsupported("VALUES");
  if (!sl->table_list.elements)
    return unsupported("the SELECT has no tables");
  for (TABLE_LIST *tl= sl->table_list.first; tl; tl= tl->next_local)
  {
    if (tl->table_function)
      return unsupported("table functions");
    if (tl->is_recursive_with_table())
      return unsupported("recursive common table expressions");
    if (tl->lock_type >= TL_FIRST_WRITE ||
        tl->lock_type == TL_READ_WITH_SHARED_LOCKS)
      return unsupported("locking clauses");
    /* The maintenance puts other tables in the place of the base tables */
#ifdef WITH_PARTITION_STORAGE_ENGINE
    if (tl->partition_names && tl->partition_names->elements)
      return unsupported("partition selection");
#endif
    if (tl->index_hints && tl->index_hints->elements)
      return unsupported("index hints");
    if (tl->vers_conditions.is_set())
      return unsupported("FOR SYSTEM_TIME");
  }
  for (SELECT_LEX_UNIT *inner= sl->first_inner_unit(); inner;
       inner= inner->next_unit())
  {
    if (inner->item)                            // not a table of the FROM
      return unsupported("subqueries");
  }
  if (sl->limit_params.explicit_limit)
    return unsupported("LIMIT");
  if (sl->order_list.elements)
    return unsupported("ORDER BY");
  if (sl->olap != UNSPECIFIED_OLAP_TYPE)
    return unsupported("GROUP BY WITH ROLLUP");
  if (sl->have_window_funcs())
    return unsupported("window functions");
  return false;
}

/**
  The tables as they were opened: only permanent user base tables, and the
  tables of the hidden views that were put into the definition
*/
bool check_opened_tables(LEX *lex, const std::deque<Mview_def> &hidden_views)
{
  for (TABLE_LIST *tl= lex->query_tables; tl; tl= tl->next_global)
  {
    if (tl->view)
      return unsupported_table(tl, "it is a view");
    if (tl->schema_table || !tl->table)
      return unsupported_table(tl, "it is not a base table");
    const TABLE_SHARE *share= tl->table->s;
    if (share->tmp_table != NO_TMP_TABLE)
      return unsupported_table(tl, "it is a temporary table");
    if (share->mview_kind && !find_hidden_view(hidden_views, tl))
      return unsupported_table(tl, "it is a materialized view");
    if (share->table_type == TABLE_TYPE_SEQUENCE)
      return unsupported_table(tl, "it is a sequence");
    if (tl->table->versioned())
      return unsupported_table(tl, "it is system versioned");
    if (share->table_category != TABLE_CATEGORY_USER)
      return unsupported_table(tl, "it is a system table");
  }
  return false;
}

typedef std::function<bool(Item*)> Item_visitor;

/** Call the visitor for the item and its arguments until it returns true */
bool visit_items(Item *item, Item_visitor visitor)
{
  return item && item->walk(&Item::call_visitor_processor, &visitor, 0);
}

/** Call a function for every ON condition of a join tree */
bool for_each_join_condition(List<TABLE_LIST> *tables,
                             const std::function<bool(Item*)> &function)
{
  List_iterator_fast<TABLE_LIST> it(*tables);
  while (TABLE_LIST *tl= it++)
  {
    if (tl->on_expr && function(tl->on_expr))
      return true;
    if (tl->nested_join &&
        for_each_join_condition(&tl->nested_join->join_list, function))
      return true;
  }
  return false;
}

bool is_timestamp(const Item *item)
{
  return item->field_type() == MYSQL_TYPE_TIMESTAMP;
}

/**
  Check an expression of the definition: it has to give the same value
  whenever and in whatever session it is evaluated.
*/
bool check_expression(Item *root, Mview_analysis *analysis)
{
  std::string what;
  visit_items(root, [&](Item *item) -> bool
  {
    if (is_timestamp(item))
      analysis->time_zone_dependent= true;
    switch (item->type()) {
    case Item::SUBSELECT_ITEM:
      what= "subqueries";
      return true;
    case Item::PARAM_ITEM:
      what= "parameters";
      return true;
    case Item::WINDOW_FUNC_ITEM:
      what= "window functions";
      return true;
    case Item::SUM_FUNC_ITEM:
      switch (((Item_sum*) item)->sum_func()) {
      case Item_sum::UDF_SUM_FUNC:
      case Item_sum::SP_AGGREGATE_FUNC:
        what= "loadable and stored aggregate functions";
        return true;
      default:
        analysis->has_aggregates= true;
        return false;
      }
    case Item::FIELD_ITEM:
    case Item::REF_ITEM:                        // what it refers to is visited
      return false;
    case Item::FUNC_ITEM:
      switch (((Item_func*) item)->functype()) {
      case Item_func::FUNC_SP:
        what= "stored functions";
        return true;
      case Item_func::UDF_FUNC:
        what= "loadable functions";
        return true;
      case Item_func::FT_FUNC:
        what= "full-text search";
        return true;
      default:
        break;
      }
      break;
    default:
      break;
    }
    Item::vcol_func_processor_result res;
    if (item->check_vcol_func_processor(&res) ||
        (res.errors & (VCOL_NOT_STRICTLY_DETERMINISTIC | VCOL_IMPOSSIBLE |
                       VCOL_NEXTVAL)))
    {
      what= "'";
      what+= res.name ? res.name : "expression";
      what+= "' is not deterministic or depends on the session";
      return true;
    }
    return false;
  });
  return what.empty() ? false : unsupported(what.c_str());
}

Item *where_condition(SELECT_LEX *sl)
{
  return sl->join ? sl->join->conds : sl->where;
}

/** Checks of the resolved select; fills in the analysis */
bool check_resolved_query(SELECT_LEX *sl, Mview_analysis *analysis)
{
  if (sl->having || (sl->join && sl->join->having))
    return unsupported("HAVING (a table cannot hide groups)");
  List_iterator_fast<Item> it(sl->item_list);
  while (Item *item= it++)
  {
    if (check_expression(item, analysis))
      return true;
  }
  if (check_expression(where_condition(sl), analysis) ||
      for_each_join_condition(&sl->top_join_list, [&](Item *cond)
                              { return check_expression(cond, analysis); }))
    return true;
  for (ORDER *group= sl->group_list.first; group; group= group->next)
  {
    if (check_expression(*group->item, analysis))
      return true;
    analysis->group_items.push_back(*group->item);
  }
  const bool grouped= sl->group_list.elements || analysis->has_aggregates;
  const bool distinct= sl->options & SELECT_DISTINCT;
  if (distinct)
  {
    if (grouped)
      return unsupported("SELECT DISTINCT with GROUP BY or aggregate "
                         "functions");
    /* DISTINCT is GROUP BY all the select expressions */
    it.rewind();
    while (Item *item= it++)
      analysis->group_items.push_back(item);
  }
  analysis->is_aggregate= grouped || distinct;
  for (Item *item : analysis->group_items)
  {
    /* GROUP BY <number> would be a position in the generated statements */
    if (item->const_item())
      return unsupported("constant GROUP BY or DISTINCT expressions");
  }
  return false;
}

/* ------------------------------------------------------------------ */
/* Row keys and column definitions                                     */
/* ------------------------------------------------------------------ */

/**
  Can the column be part of a row key made of columns: the maintenance
  compares the values that it decodes from row images to it exactly.
*/
bool row_key_column(const Field *field)
{
  if (field->invisible > INVISIBLE_USER || field->vcol_info ||
      (field->flags & BLOB_FLAG))
    return false;
  switch (field->real_type()) {
  case MYSQL_TYPE_FLOAT:                        // no exact literal
  case MYSQL_TYPE_GEOMETRY:
  case MYSQL_TYPE_NULL:
    return false;
  default:
    return true;
  }
}

/**
  The row key of a base table instance (see Mview_key_kind): the PRIMARY KEY;
  else a UNIQUE key of NOT NULL columns; else, for a join view, every column
  that row_key_column() accepts; else none.
*/
Mview_key_kind choose_row_key(const TABLE *table, bool aggregate,
                              Field_vector *fields)
{
  const TABLE_SHARE *share= table->s;
  const uint primary= share->primary_key;

  for (uint pass= 0; pass <= share->keys; pass++)
  {
    /* The primary key first, then the others */
    const uint nr= pass ? pass - 1 : primary;
    if (nr >= share->keys || (pass && nr == primary))
      continue;
    const KEY *key= table->key_info + nr;
    bool usable= (key->flags & HA_NOSAME) && !(key->flags & HA_NULL_PART_KEY) &&
                 key->algorithm != HA_KEY_ALG_LONG_HASH &&
                 !key->without_overlaps;
    fields->clear();
    for (uint part= 0; usable && part < key->user_defined_key_parts; part++)
    {
      /* The column: the field of a key part on a prefix is another one */
      const Field *field= table->field[key->key_part[part].fieldnr - 1];
      usable= field->invisible <= INVISIBLE_USER;
      fields->push_back(field);
    }
    if (usable && !fields->empty())
      return pass ? Mview_key_kind::UNIQUE : Mview_key_kind::PRIMARY;
  }
  fields->clear();
  if (aggregate)
    return Mview_key_kind::NONE;
  for (Field **ptr= table->field; *ptr; ptr++)
  {
    if (row_key_column(*ptr))
      fields->push_back(*ptr);
  }
  return Mview_key_kind::COLUMNS;
}

/**
  The row key of a table instance of the definition. An aggregate view has
  one row per group: the group columns are the key of a hidden view.
*/
Mview_key_kind instance_row_key(const TABLE_LIST *tl, const Mview_def *hidden,
                                bool aggregate, Field_vector *fields)
{
  if (!aggregate && hidden && hidden->is_aggregate &&
      !hidden->view_group_columns.empty())
  {
    fields->clear();
    for (const std::string &name : hidden->view_group_columns)
      for (Field **ptr= tl->table->field; *ptr; ptr++)
        if (name == (*ptr)->field_name.str && row_key_column(*ptr))
          fields->push_back(*ptr);
    if (fields->size() == hidden->view_group_columns.size())
      return Mview_key_kind::COLUMNS;
  }
  return choose_row_key(tl->table, aggregate, fields);
}

/**
  Is the type DOUBLE(M,D), whose values are rounded when they are stored.
  STDDEV() of an INT column has such a type, for example, but it is not rounded
  when something is computed from it.
*/
bool is_rounded_double(const Field *field)
{
  return field->type() == MYSQL_TYPE_DOUBLE &&
         field->decimals() < FLOATING_POINT_DECIMALS;
}

/**
  "type [CHARACTER SET cs COLLATE cl]" of a column for the values of a field
  @param exact  more is computed from the values: do not round them
*/
std::string column_type(const Field *field, bool exact= false)
{
  if (field->type() == MYSQL_TYPE_NULL)
    return "binary(0)";
  if (exact && is_rounded_double(field))
    return "double";
  StringBuffer<MAX_FIELD_WIDTH> type(system_charset_info);
  field->sql_type(type);
  std::string res(type.ptr(), type.length());
  if (field->has_charset() && field->charset() != &my_charset_bin)
  {
    res+= " CHARACTER SET " + to_std(field->charset()->cs_name);
    res+= " COLLATE " + to_std(field->charset()->coll_name);
  }
  return res;
}

/**
  The type of a column of the user. The columns of a hidden view keep the
  exact values; what the type would be is noted for the definitions that read
  the column.
*/
std::string user_column_type(const Field *field, const std::string &name,
                             Mview_def *def)
{
  const bool hidden= !def->owner.empty();
  if (hidden && is_rounded_double(field))
    def->double_columns[name]= {field->field_length, field->decimals()};
  return column_type(field, hidden);
}

/**
  The type of an INVISIBLE column that the generated columns read. Not CHAR:
  its value depends on the sql_mode (PAD_CHAR_TO_FULL_LENGTH), so it cannot
  be used in a STORED generated column.
*/
std::string stored_type(const Field *field)
{
  const std::string type= column_type(field, true);
  return field->real_type() == MYSQL_TYPE_STRING &&
         !type.compare(0, 5, "char(") ? "var" + type : type;
}

/**
  Every column is nullable: a column of an outer joined table is NULL in a
  NULL-extended row, and nothing is gained from NOT NULL in a table nobody
  inserts into.
*/
std::string column_definition(const std::string &name,
                              const std::string &type, bool invisible)
{
  return quote(name) + " " + type + (invisible ? " NULL INVISIBLE" : " NULL");
}

/** Can the columns make a secondary index without prefixes */
bool indexable(const Field_vector &fields)
{
  size_t length= 0;
  if (fields.empty() || fields.size() > 16)
    return false;
  for (const Field *field : fields)
  {
    if ((field->flags & BLOB_FLAG) || field->type() == MYSQL_TYPE_NULL ||
        field->real_type() == MYSQL_TYPE_GEOMETRY)
      return false;
    length+= field->pack_length() + 3;
  }
  return length <= 3000;
}

/** Makes the fields that CREATE TABLE ... SELECT would make */
class Result_fields
{
  THD *m_thd;
  TABLE m_table;
  TABLE_SHARE m_share;
public:
  explicit Result_fields(THD *thd) :m_thd(thd)
  {
    m_table.reset();
    m_table.s= &m_share;
    init_tmp_table_share(thd, &m_share, "", 0, "", "", true);
    m_table.in_use= thd;
  }
  Field *make(Item *item)
  {
    Field *field= item->create_field_for_create_select(m_thd->mem_root,
                                                       &m_table);
    if (!field && !m_thd->is_error())
      my_error(ER_OUT_OF_RESOURCES, MYF(0));
    return field;
  }
};

/* ------------------------------------------------------------------ */
/* Building the definition                                             */
/* ------------------------------------------------------------------ */

std::string print_item(Item *item, enum_query_type type= QT_ORDINARY)
{
  StringBuffer<512> buffer(&my_charset_utf8mb4_bin);
  item->print(&buffer, type);
  return std::string(buffer.ptr(), buffer.length());
}

/**
  A select list may have a name twice: `SELECT a.k, b.k` gives a view with the
  columns k and k_2.
*/
void number_duplicate_names(THD *thd, List<Item> &items)
{
  std::vector<Item*> list;
  List_iterator_fast<Item> it(items);
  while (Item *item= it++)
    list.push_back(item);
  auto find= [&](const LEX_CSTRING &name, size_t end)
  {
    for (size_t i= 0; i < end; i++)
      if (list[i]->name.streq(name))
        return true;
    return false;
  };
  for (size_t i= 1; i < list.size(); i++)
  {
    Item *item= list[i];
    if (!find(item->name, i))
      continue;
    const size_t length= Well_formed_prefix(system_charset_info,
                                            item->name.str, item->name.length,
                                            NAME_CHAR_LEN - 5).length();
    const std::string base(item->name.str, length);
    std::string name;
    uint n= 2;
    do
      name= base + "_" + std::to_string(n++);
    while (find(to_lex(name), list.size()));
    item->set_name(thd, to_lex(name));
    item->base_flags|= item_base_t::IS_EXPLICIT_NAME;
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_NOTE, ER_DUP_FIELDNAME,
                        "Column %u of the materialized view is named '%s': "
                        "its name is the name of an earlier column",
                        (uint) i + 1, name.c_str());
  }
}

/**
  The names of the columns of a view.
  @param list    the names that the user gave them; may be empty
  @param hidden  a common table expression or a derived table
*/
bool user_column_names(THD *thd, SELECT_LEX *sl,
                       const std::vector<LEX_CSTRING> &list, bool hidden,
                       String_vector *names)
{
  List_iterator_fast<Item> it(sl->item_list);
  Item *item;
  if (!list.empty())
  {
    if (list.size() != sl->item_list.elements)
    {
      const uint error= hidden ? ER_WITH_COL_WRONG_LIST : ER_VIEW_WRONG_LIST;
      my_message(error, ER_THD(thd, error), MYF(0));
      return true;
    }
    for (const LEX_CSTRING &name : list)
    {
      item= it++;
      item->set_name(thd, name);
      item->base_flags|= item_base_t::IS_EXPLICIT_NAME;
    }
    it.rewind();
  }
  make_valid_column_names(thd, sl->item_list);
  /* The columns of a derived table are found by their names */
  if (list.empty() && !hidden)
    number_duplicate_names(thd, sl->item_list);
  if (check_duplicate_names(thd, sl->item_list, 1))
    return true;
  while ((item= it++))
  {
    if (!strncasecmp(item->name.str, STRING_WITH_LEN(MVIEW_INTERNAL_PREFIX)))
    {
      my_error(ER_WRONG_COLUMN_NAME, MYF(0), item->name.str);
      return true;
    }
    names->push_back(to_std(item->name));
  }
  return false;
}

bool is_null_supplying(const TABLE_LIST *tl)
{
  for ( ; tl; tl= tl->embedding)
  {
    if (tl->outer_join & (JOIN_TYPE_LEFT | JOIN_TYPE_RIGHT))
      return true;
  }
  return false;
}

std::string print_from(THD *thd, SELECT_LEX *sl, enum_query_type type)
{
  StringBuffer<1024> buffer(&my_charset_utf8mb4_bin);
  sl->print_from(thd, &buffer, type);
  return "FROM " + std::string(buffer.ptr(), buffer.length());
}

/**
  The parts that join views and aggregate views share: the table instances,
  the columns they are referenced by, FROM and WHERE.

  Every column reference of the definition is made to print as
  `alias`.`column`, so that the maintenance can put another table with the
  same columns under the alias (see Mview_def::from_template).
*/
bool build_tables(THD *thd, SELECT_LEX *sl, const Mview_analysis &analysis,
                  const std::deque<Mview_def> &hidden_views, Mview_def *def)
{
  {
    StringBuffer<1024> buffer(&my_charset_utf8mb4_bin);
    sl->master_unit()->print(&buffer, enum_query_type(QT_VIEW_INTERNAL |
                                                  QT_NO_DATA_EXPANSION));
    def->definition.assign(buffer.ptr(), buffer.length());
  }

  std::vector<TABLE_LIST*> leaves;
  std::vector<std::vector<bool>> referenced;
  bool root_found= false;
  List_iterator_fast<TABLE_LIST> li(sl->leaf_tables);
  while (TABLE_LIST *tl= li++)
  {
    Mview_table mt;
    mt.db= to_std(tl->db);
    mt.table= to_std(tl->table_name);
    mt.alias= to_std(tl->alias);
    mt.null_supplying= is_null_supplying(tl);
    for (const TABLE_LIST *other : leaves)
    {
      if (tl->alias.streq(other->alias))
      {
        /* db1.t and db2.t: legal, but alias.column would be ambiguous */
        my_error(ER_NONUNIQ_TABLE, MYF(0), tl->alias.str);
        return true;
      }
    }
    if (!root_found && !mt.null_supplying)
    {
      def->root= (unsigned) def->tables.size();
      root_found= true;
    }
    Field_vector key;
    const Mview_def *hidden= find_hidden_view(hidden_views, tl);
    if (hidden)
    {
      mt.hidden= true;
      def->time_zone_dependent|= hidden->time_zone_dependent;
    }
    mt.key_kind= instance_row_key(tl, hidden, analysis.is_aggregate, &key);
    referenced.emplace_back(tl->table->s->fields, false);
    for (const Field *field : key)
    {
      mt.pk_columns.push_back(to_std(field->field_name));
      referenced.back()[field->field_index]= true;
    }
    def->tables.push_back(mt);
    leaves.push_back(tl);
  }
  if (!root_found)
    return unsupported("every table is on the inner side of an outer join");

  auto collect= [&](Item *root) -> bool
  {
    return visit_items(root, [&](Item *item) -> bool
    {
      if (item->type() != Item::FIELD_ITEM)
        return false;
      Item_field *field= (Item_field*) item;
      for (size_t i= 0; i < leaves.size(); i++)
      {
        if (leaves[i]->table == field->field->table)
        {
          referenced[i][field->field->field_index]= true;
          field->db_name= Lex_ident_db();
          return false;
        }
      }
      return true;
    });
  };
  bool foreign= false;
  List_iterator_fast<Item> it(sl->item_list);
  while (Item *item= it++)
    foreign|= collect(item);
  for (Item *item : analysis.group_items)
    foreign|= collect(item);
  foreign|= collect(where_condition(sl));
  foreign|= for_each_join_condition(&sl->top_join_list, collect);
  if (foreign)
    return unsupported("a column of an unknown table");
  for (size_t i= 0; i < leaves.size(); i++)
  {
    for (uint f= 0; f < leaves[i]->table->s->fields; f++)
    {
      if (referenced[i][f])
        def->tables[i].ref_columns.
          push_back(to_std(leaves[i]->table->field[f]->field_name));
    }
  }

  def->from_sql= print_from(thd, sl, QT_NO_DATA_EXPANSION);
  {
    std::vector<Lex_ident_table> saved;
    String_vector sources;
    sources.reserve(leaves.size());
    for (size_t i= 0; i < leaves.size(); i++)
    {
      saved.push_back(leaves[i]->table_name);
      sources.push_back(MVIEW_INTERNAL_PREFIX "source$" + std::to_string(i));
      leaves[i]->table_name= Lex_ident_table(to_lex(sources.back()));
    }
    def->from_template=
      print_from(thd, sl, enum_query_type(QT_NO_DATA_EXPANSION |
                                          QT_ITEM_IDENT_SKIP_DB_NAMES));
    for (size_t i= 0; i < leaves.size(); i++)
      leaves[i]->table_name= saved[i];
  }
  if (Item *where= where_condition(sl))
    def->where_sql= print_item(where);
  return false;
}

/** The layout and the metadata of a join view */
bool build_join_view(THD *thd, SELECT_LEX *sl,
                     const std::deque<Mview_def> &hidden_views,
                     Mview_def *def, Mview_build *build)
{
  Result_fields result_fields(thd);
  struct Plain_column
  {
    const Field *base;
    std::string name, type;
  };
  /* The user columns that are a column of a table instance as it is */
  std::vector<Plain_column> plain_columns;

  def->detail_select= "SELECT ";
  List_iterator_fast<Item> it(sl->item_list);
  for (const std::string &name : def->user_columns)
  {
    Item *item= it++;
    Field *field= result_fields.make(item);
    if (!field)
      return true;
    const std::string type= user_column_type(field, name, def);
    build->column_definitions.push_back(column_definition(name, type, false));
    if (item->real_item()->type() == Item::FIELD_ITEM)
      plain_columns.push_back({((Item_field*) item->real_item())->field, name,
                               type});
    if (!def->detail_columns.empty())
    {
      def->detail_select+= ", ";
      def->detail_columns+= ", ";
    }
    def->detail_select+= print_item(item) + " AS " + quote(name);
    def->detail_columns+= quote(name);
  }

  /*
    The row key of every table instance, in a column of the user that is
    exactly the column of the instance, else in an INVISIBLE column.
  */
  List_iterator_fast<TABLE_LIST> li(sl->leaf_tables);
  for (size_t instance= 0; instance < def->tables.size(); instance++)
  {
    Mview_table &mt= def->tables[instance];
    const std::string number= std::to_string(instance);
    Field_vector key;
    const TABLE_LIST *tl= li++;
    instance_row_key(tl, find_hidden_view(hidden_views, tl), false, &key);
    for (size_t part= 0; part < key.size(); part++)
    {
      const Field *field= key[part];
      const std::string type= column_type(field);
      std::string key_column;
      for (const Plain_column &plain : plain_columns)
      {
        if (plain.base == field && plain.type == type)
        {
          key_column= plain.name;
          break;
        }
      }
      if (key_column.empty())
      {
        key_column= MVIEW_INTERNAL_PREFIX "pk" + number + "_" +
                    std::to_string(part);
        build->column_definitions.push_back(column_definition(key_column, type,
                                                              true));
        def->detail_select+= ", " + quote(mt.alias) + "." +
                             quote(mt.pk_columns[part]) + " AS " +
                             quote(key_column);
        def->detail_columns+= ", " + quote(key_column);
      }
      mt.key_columns.push_back(key_column);
    }
    /* The first columns of a wide key narrow the rows down just as well */
    Field_vector indexed(key.begin(),
                         key.begin() + std::min<size_t>(key.size(), 16));
    while (!indexed.empty() && !indexable(indexed))
      indexed.pop_back();
    if (!indexed.empty())
    {
      std::string columns;
      for (size_t part= 0; part < indexed.size(); part++)
        columns+= (part ? ", " : "") + quote(mt.key_columns[part]);
      build->index_definitions.push_back("KEY " +
                                         quote(MVIEW_INTERNAL_PREFIX "ix_pk" +
                                               number) + " (" + columns + ")");
    }
  }
  /* The statements that fill the view never name it */
  build->column_definitions.push_back(quote(MVIEW_INTERNAL_PREFIX "row_id") +
    " bigint unsigned NOT NULL AUTO_INCREMENT INVISIBLE PRIMARY KEY");
  return false;
}

/* ------------------------------------------------------------------ */
/* Aggregate views                                                     */
/* ------------------------------------------------------------------ */

/** Prints as a piece of SQL over the columns of the view table */
class Item_mview_sql: public Item_null
{
  LEX_CSTRING m_sql;
public:
  Item_mview_sql(THD *thd, const LEX_CSTRING &sql) :Item_null(thd), m_sql(sql)
  {}
  void print(String *str, enum_query_type) override
  { str->append(m_sql.str, m_sql.length); }
  Item *shallow_copy(THD *thd) const override
  { return get_item_copy<Item_mview_sql>(thd, this); }
  Item *deep_copy(THD *thd) const override
  { return shallow_copy_with_checks(thd); }
};

/**
  Builds the layout of an aggregate view: the aggregate states, and the user
  columns as generated columns over the states and the group columns.
*/
class Aggregate_builder
{
  THD *m_thd;
  const std::vector<Item*> &m_group_items;
  Mview_def *m_def;
  Result_fields *m_result_fields;

public:
  String_vector state_definitions;

  Aggregate_builder(THD *thd, const std::vector<Item*> &group_items,
                    Mview_def *def, Result_fields *result_fields)
   :m_thd(thd), m_group_items(group_items), m_def(def),
    m_result_fields(result_fields)
  {}

  /**
    The expression with the GROUP BY expressions and the aggregate functions
    in it replaced by columns of the view table.
    @return NULL on error (reported)
  */
  Item *rewrite(Item *item)
  {
    for (size_t i= 0; i < m_group_items.size(); i++)
    {
      if (item == m_group_items[i] ||
          item->real_item() == m_group_items[i]->real_item() ||
          item->real_item()->eq(m_group_items[i]->real_item(),
                                Item::Eq_config(true)))
        return sql_item(quote(m_def->view_group_columns[i]));
    }
    switch (item->type()) {
    case Item::SUM_FUNC_ITEM:
      return finalise((Item_sum*) item);
    case Item::REF_ITEM:
      return rewrite(*((Item_ref*) item)->ref);
    case Item::FIELD_ITEM:
      unsupported(("column " + print_item(item) + " must be a GROUP BY "
                   "expression or inside an aggregate function").c_str());
      return NULL;
    case Item::COND_ITEM:
    {
      List_iterator<Item> it(*((Item_cond*) item)->argument_list());
      while (Item *arg= it++)
      {
        Item *replacement= rewrite(arg);
        if (!replacement)
          return NULL;
        if (replacement != arg)
          m_thd->change_item_tree(it.ref(), replacement);
      }
      return item;
    }
    case Item::FUNC_ITEM:
    {
      Item_func *func= (Item_func*) item;
      for (uint i= 0; i < func->argument_count(); i++)
      {
        Item *replacement= rewrite(func->arguments()[i]);
        if (!replacement)
          return NULL;
        if (replacement != func->arguments()[i])
          m_thd->change_item_tree(func->arguments() + i, replacement);
      }
      return item;
    }
    default:
      break;
    }
    /* A constant stays; anything else that has columns is not known */
    if (visit_items(item, [](Item *sub)
                    { return sub->type() == Item::FIELD_ITEM ||
                             sub->type() == Item::SUM_FUNC_ITEM; }))
    {
      unsupported("this kind of expression over GROUP BY expressions and "
                  "aggregate functions");
      return NULL;
    }
    return item;
  }

private:
  Item *sql_item(const std::string &sql)
  {
    const char *text= m_thd->strmake(sql.data(), sql.size());
    return text ? new (m_thd->mem_root)
                    Item_mview_sql(m_thd, {text, sql.size()}) : NULL;
  }

  /** The state of a kind and an aggregate; made if there is none yet */
  int state(Mview_agg_state::Kind kind, const std::string &arg_sql,
            const std::string &full_sql, const std::string &type,
            int count_state)
  {
    for (size_t i= 0; i < m_def->states.size(); i++)
    {
      if (m_def->states[i].kind == kind &&
          m_def->states[i].full_sql == full_sql)
        return (int) i;
    }
    Mview_agg_state s;
    s.kind= kind;
    s.column= MVIEW_INTERNAL_PREFIX "s" + std::to_string(m_def->states.size());
    s.arg_sql= arg_sql;
    s.full_sql= full_sql;
    s.count_state= count_state;
    state_definitions.push_back(column_definition(s.column, type, true));
    m_def->states.push_back(s);
    return (int) m_def->states.size() - 1;
  }

  std::string column(int index) const
  { return quote(m_def->states[index].column); }

  int count_state(const std::string &arg_sql)
  {
    return state(Mview_agg_state::COUNT, arg_sql, "count(" + arg_sql + ")",
                 "bigint", -1);
  }

  static std::string decimal_type(uint precision, uint scale)
  {
    return "decimal(" +
           std::to_string(MY_MIN(precision, DECIMAL_MAX_PRECISION)) + "," +
           std::to_string(MY_MIN(scale, DECIMAL_MAX_SCALE)) + ")";
  }

  static bool is_exact(const Item *arg)
  {
    return arg->result_type() == INT_RESULT ||
           arg->result_type() == DECIMAL_RESULT;
  }

  /** SUM(arg), paired with COUNT(arg) */
  int sum_state(Item *arg, const std::string &arg_sql)
  {
    const int count= count_state(arg_sql);
    const std::string type= is_exact(arg) ?
      decimal_type(arg->decimal_precision() + DECIMAL_LONGLONG_DIGITS,
                   arg->decimals) : "double";
    return state(Mview_agg_state::SUM, arg_sql, "sum(" + arg_sql + ")", type,
                 count);
  }

  /** The value of an aggregate function from the columns of the view */
  Item *finalise(Item_sum *sum)
  {
    const bool one_arg= sum->get_arg_count() == 1;
    Item *arg= one_arg ? sum->get_arg(0) : NULL;
    const std::string arg_sql= one_arg ? print_item(arg) : "";
    switch (one_arg ? sum->sum_func() : Item_sum::GROUP_CONCAT_FUNC) {
    case Item_sum::COUNT_FUNC:
      /* COUNT(*), COUNT(1): the number of rows */
      if (arg->const_item() && !arg->maybe_null())
        return sql_item(quote(m_def->count_column));
      return sql_item(column(count_state(arg_sql)));
    case Item_sum::SUM_FUNC:
      return sql_item(column(sum_state(arg, arg_sql)));
    case Item_sum::AVG_FUNC:
    {
      const int s= sum_state(arg, arg_sql);
      return sql_item("(" + column(s) + " / nullif(" +
                      column(m_def->states[s].count_state) + ",0))");
    }
    case Item_sum::MIN_FUNC:
    case Item_sum::MAX_FUNC:
    {
      const bool is_min= sum->sum_func() == Item_sum::MIN_FUNC;
      Field *field= m_result_fields->make(sum);
      if (!field)
        return NULL;
      return sql_item(column(state(is_min ? Mview_agg_state::MIN :
                                            Mview_agg_state::MAX, arg_sql,
                                   (is_min ? "min(" : "max(") + arg_sql + ")",
                                   stored_type(field), -1)));
    }
    case Item_sum::STD_FUNC:
    case Item_sum::VARIANCE_FUNC:
    {
      /*
        From the number of the values n, their sum and the sum of their
        squares: n * SUM(x * x) - SUM(x) * SUM(x) is exact. Not for floating
        point numbers (the difference of two large sums loses the digits of
        a small variance), and not for numbers so long that the sums do not
        fit a DECIMAL: these are computed again.
      */
      const uint digits= arg->decimal_precision();
      if (!is_exact(arg) || digits > 13)
        break;
      const int s= sum_state(arg, arg_sql);
      const int c= m_def->states[s].count_state;
      const std::string square= "((" + arg_sql + ") * (" + arg_sql + "))";
      const int q= state(Mview_agg_state::SUM, square, "sum(" + square + ")",
                         decimal_type(2 * digits + DECIMAL_LONGLONG_DIGITS,
                                      2 * arg->decimals), c);
      const bool sample= ((Item_sum_variance*) sum)->sample != 0;
      const std::string n= column(c);
      const std::string variance=
        "(case when " + n + (sample ? " > 1" : " > 0") + " then cast((" + n +
        " * " + column(q) + ") - (" + column(s) + " * " + column(s) +
        ") as double) / (cast(" + n + " as double) * " +
        (sample ? "(" + n + " - 1)" : n) + ") end)";
      return sql_item(sum->sum_func() == Item_sum::STD_FUNC ?
                      "sqrt" + variance : variance);
    }
    default:
      break;
    }
    /* Any other aggregate function: its value is stored and recomputed */
    Field *field= m_result_fields->make(sum);
    if (!field)
      return NULL;
    return sql_item(column(state(Mview_agg_state::RECOMPUTE, arg_sql,
                                 print_item(sum), stored_type(field), -1)));
  }
};

/** The layout and the metadata of an aggregate view */
bool build_aggregate_view(THD *thd, SELECT_LEX *sl,
                          const std::vector<Item*> &group_items,
                          Mview_def *def, Mview_build *build)
{
  Result_fields result_fields(thd);
  def->is_aggregate= true;
  def->state_name= state_table_name(def->name);
  if (def->state_name.empty())
  {
    my_error(ER_TOO_LONG_IDENT, MYF(0), def->name.c_str());
    return true;
  }
  def->count_column= MVIEW_INTERNAL_PREFIX "count";

  Field_vector group_fields;
  std::string index_columns;
  for (size_t i= 0; i < group_items.size(); i++)
  {
    const std::string name= MVIEW_INTERNAL_PREFIX "g" + std::to_string(i);
    Field *field= result_fields.make(group_items[i]);
    if (!field)
      return true;
    def->group_exprs.push_back(print_item(group_items[i]));
    def->view_group_columns.push_back(name);
    build->column_definitions.push_back(column_definition(name,
                                                          stored_type(field),
                                                          true));
    group_fields.push_back(field);
    index_columns+= (i ? ", " : "") + quote(name);
  }
  if (indexable(group_fields))
    build->index_definitions.push_back("KEY " +
                                       quote(MVIEW_INTERNAL_PREFIX "ix_group") +
                                       " (" + index_columns + ")");
  build->column_definitions.push_back(column_definition(def->count_column,
                                                        "bigint", true));

  /*
    The types of the user columns first, from the expressions as they are;
    then the expressions over the columns of the view.
  */
  String_vector types, generated;
  List_iterator_fast<Item> it(sl->item_list);
  for (const std::string &name : def->user_columns)
  {
    Field *field= result_fields.make(it++);
    if (!field)
      return true;
    types.push_back(user_column_type(field, name, def));
  }
  Aggregate_builder builder(thd, group_items, def, &result_fields);
  it.rewind();
  for (size_t i= 0; i < types.size(); i++)
  {
    Item *expr= builder.rewrite(it++);
    if (!expr)
      return true;
    generated.push_back(quote(def->user_columns[i]) + " " + types[i] +
                        " GENERATED ALWAYS AS (" + print_item(expr) +
                        ") STORED");
  }
  for (const std::string &state : builder.state_definitions)
    build->column_definitions.push_back(state);
  for (const std::string &column : generated)
    build->column_definitions.push_back(column);

  /*
    Deltas can be added if no row is NULL-extended and every state is one
    that can be added to.
  */
  def->delta_capable= true;
  for (const Mview_table &mt : def->tables)
  {
    if (mt.null_supplying)
      def->delta_capable= false;
  }
  for (const Mview_agg_state &state : def->states)
  {
    if (state.kind == Mview_agg_state::RECOMPUTE)
      def->delta_capable= false;
  }
  return false;
}

/**
  One query block of the definition: the definition itself, or a common table
  expression or a derived table of it.
*/
struct Mview_block
{
  SELECT_LEX_UNIT *unit;
  /// The table reference that reads it; NULL for the definition itself
  TABLE_LIST *reader;
  /// The names that the user gave the columns
  std::vector<LEX_CSTRING> columns;
};

/**
  Collect the query blocks of a definition, a block after the blocks that it
  reads, and check the parse tree of each.

  The parser has put a copy of the common table expression at every
  reference to it. One that nothing refers to is not a part of the view.
*/
bool collect_blocks(SELECT_LEX_UNIT *unit, TABLE_LIST *reader,
                    std::vector<Mview_block> *blocks)
{
  if (check_parsed_query(unit))
    return true;
  for (TABLE_LIST *tl= unit->first_select()->table_list.first; tl;
       tl= tl->next_local)
  {
    if (tl->derived && collect_blocks(tl->derived, tl, blocks))
      return true;
  }
  Mview_block block= {unit, reader, {}};
  /* t(a, b) names the columns of the table, and overrides WITH t(a, b) */
  if (reader)
  {
    List<Lex_ident_sys> *names= reader->column_names;
    if ((!names || !names->elements) && reader->with)
      names= &reader->with->column_list;
    if (names)
    {
      List_iterator_fast<Lex_ident_sys> it(*names);
      while (const Lex_ident_sys *name= it++)
        block.columns.push_back(*name);
    }
  }
  else
  {
    List_iterator_fast<LEX_CSTRING> it(unit->thd->lex->view_list);
    while (const LEX_CSTRING *name= it++)
      block.columns.push_back(*name);
  }
  blocks->push_back(block);
  return false;
}

/**
  Lets the query blocks of the definition be analysed one after the other, as
  if each was the statement: with only its own tables in the list of the
  tables of the statement, and with the tables of hidden views in the place of
  the common table expressions and derived tables that it reads.

  The destructor restores the parse tree, for the next execution of a prepared
  statement.
*/
class Definition_tables
{
  LEX *m_lex;
  struct Saved_table
  {
    TABLE_LIST *tl, *next_global, **prev_global;
  };
  std::vector<Saved_table> m_tables;
  struct Saved_reader
  {
    TABLE_LIST *tl;
    SELECT_LEX_UNIT *derived;
    With_element *with;
    table_map with_internal_reference_map;
    LEX_CSTRING db, table_name;
    List<Lex_ident_sys> *column_names;
    GRANT_INFO grant;
  };
  std::deque<Saved_reader> m_readers;
  std::vector<std::pair<SELECT_LEX_UNIT*, With_clause*>> m_with_clauses;
  TABLE_LIST *m_query_tables, **m_query_tables_last;
  TABLE_LIST **m_query_tables_own_last;
  const uint8 m_derived_tables;

public:
  Definition_tables(LEX *lex, const std::vector<Mview_block> &blocks)
   :m_lex(lex), m_query_tables(lex->query_tables),
    m_query_tables_last(lex->query_tables_last),
    m_query_tables_own_last(lex->query_tables_own_last),
    m_derived_tables(lex->derived_tables)
  {
    for (TABLE_LIST *tl= lex->query_tables; tl; tl= tl->next_global)
      m_tables.push_back({tl, tl->next_global, tl->prev_global});
    for (const Mview_block &block : blocks)
    {
      m_with_clauses.push_back({block.unit, block.unit->with_clause});
      block.unit->with_clause= NULL;
    }
    lex->derived_tables= 0;
  }
  ~Definition_tables()
  {
    for (Saved_reader &saved : m_readers)
    {
      TABLE_LIST *tl= saved.tl;
      tl->derived= saved.derived;
      tl->with= saved.with;
      tl->with_internal_reference_map= saved.with_internal_reference_map;
      tl->db= Lex_ident_db(saved.db);
      tl->table_name= Lex_ident_table(saved.table_name);
      tl->column_names= saved.column_names;
      tl->grant= saved.grant;
    }
    for (const auto &saved : m_with_clauses)
      saved.first->with_clause= saved.second;
    for (const Saved_table &saved : m_tables)
    {
      saved.tl->next_global= saved.next_global;
      saved.tl->prev_global= saved.prev_global;
    }
    m_lex->query_tables= m_query_tables;
    m_lex->query_tables_last= m_query_tables_last;
    m_lex->query_tables_own_last= m_query_tables_own_last;
    m_lex->derived_tables= m_derived_tables;
  }

  /** The tables of the statement are those of the block */
  void set_block(const Mview_block &block)
  {
    TABLE_LIST **last= &m_lex->query_tables;
    for (TABLE_LIST *tl= block.unit->first_select()->table_list.first; tl;
         tl= tl->next_local)
    {
      *last= tl;
      tl->prev_global= last;
      last= &tl->next_global;
    }
    *last= NULL;
    m_lex->query_tables_last= last;
    m_lex->query_tables_own_last= NULL;
  }

  /**
    The reader reads the table of the hidden view.
    @retval false  out of memory
  */
  bool set_hidden_view(TABLE_LIST *tl, const Mview_def &def)
  {
    THD *thd= m_lex->thd;
    m_readers.push_back({tl, tl->derived, tl->with,
                         tl->with_internal_reference_map, tl->db,
                         tl->table_name, tl->column_names, tl->grant});
    const LEX_CSTRING
      db= {thd->strmake(def.db.data(), def.db.size()), def.db.size()},
      name= {thd->strmake(def.name.data(), def.name.size()), def.name.size()};
    if (!db.str || !name.str)
      return false;
    tl->derived= NULL;
    tl->with= NULL;
    tl->with_internal_reference_map= 0;
    tl->column_names= NULL;
    tl->db= Lex_ident_db(db);
    tl->table_name= Lex_ident_table(name);
    tl->grant.privilege= access_t(SELECT_ACL);
    MDL_REQUEST_INIT(&tl->mdl_request, MDL_key::TABLE, db.str, name.str,
                     MDL_SHARED_READ, MDL_TRANSACTION);
    return true;
  }
};

/**
  Gives the DOUBLE columns of hidden views the lengths and decimals of the
  expressions that they are, while a definition that reads them is analysed:
  its columns get the types that they have in the query of the user.
*/
class Hidden_column_types
{
  struct Saved
  {
    Field_real *field;
    uint32 length;
    uint decimals;
    bool not_fixed;
  };
  std::vector<Saved> m_fields;

  static void set(Field_real *field, uint32 length, uint decimals,
                  bool not_fixed)
  {
    field->field_length= length;
    const_cast<decimal_digits_t&>(field->dec)= (decimal_digits_t) decimals;
    field->not_fixed= not_fixed;
  }
public:
  Hidden_column_types(TABLE_LIST *tables,
                      const std::deque<Mview_def> &hidden_views)
  {
    for (TABLE_LIST *tl= tables; tl; tl= tl->next_global)
    {
      const Mview_def *hidden= find_hidden_view(hidden_views, tl);
      if (!hidden || !tl->table)
        continue;
      for (Field **ptr= tl->table->field; *ptr; ptr++)
      {
        auto type= hidden->double_columns.find(to_std((*ptr)->field_name));
        if (type == hidden->double_columns.end())
          continue;
        Field_real *field= static_cast<Field_real*>(*ptr);
        m_fields.push_back({field, field->field_length, field->dec,
                            field->not_fixed});
        set(field, type->second.first, type->second.second, false);
      }
    }
  }
  /** Before the tables are closed: others use them */
  ~Hidden_column_types()
  {
    for (const Saved &saved : m_fields)
      set(saved.field, saved.length, saved.decimals, saved.not_fixed);
  }
};

/**
  Open the tables of a query block, which are the tables of the statement now,
  resolve and check it, and build the metadata. The tables are closed again
  when this returns.
*/
bool analyse_definition(THD *thd, const Mview_block &block,
                        const std::deque<Mview_def> &hidden_views,
                        Mview_def *def, Mview_build *build)
{
  LEX *lex= thd->lex;
  SELECT_LEX *sl= block.unit->first_select();
  /*
    The resolver keeps the expressions printable for CREATE VIEW (it looks
    at SQLCOM_CREATE_VIEW and at the context analysis flag).
  */
  const enum_sql_command save_command= lex->sql_command;
  const uint8 save_context= lex->context_analysis_only;
  lex->sql_command= SQLCOM_CREATE_VIEW;

  bool res= thd->open_temporary_tables(lex->query_tables) ||
            open_and_lock_tables(thd, lex->query_tables, TRUE, 0) ||
            check_opened_tables(lex, hidden_views);
  if (!res)
  {
    lex->context_analysis_only|= CONTEXT_ANALYSIS_ONLY_VIEW;
    if (!block.reader)
      lex->resolve_optimizer_hints();
    Mview_analysis analysis;
    Hidden_column_types types(lex->query_tables, hidden_views);
    res= block.unit->prepare(NULL, 0, 0) ||
         check_resolved_query(sl, &analysis) ||
         user_column_names(thd, sl, block.columns, block.reader != NULL,
                           &def->user_columns);
    if (!res)
    {
      def->time_zone_dependent= analysis.time_zone_dependent;
      /* Print the way the internal statements are parsed */
      Sql_mode_instant_set sms(thd, 0);
      res= build_tables(thd, sl, analysis, hidden_views, def) ||
           (analysis.is_aggregate ?
            build_aggregate_view(thd, sl, analysis.group_items, def, build) :
            build_join_view(thd, sl, hidden_views, def, build));
    }
  }
  res|= thd->is_error();

  block.unit->cleanup();
  lex->sql_command= save_command;
  lex->context_analysis_only= save_context;
  if (res)
    trans_rollback_stmt(thd);
  else
    res= trans_commit_stmt(thd);
  close_thread_tables(thd);
  if (!res)
    res= trans_commit(thd);
  thd->release_transactional_locks();
  return res;
}

/* ------------------------------------------------------------------ */
/* Filling the view                                                    */
/* ------------------------------------------------------------------ */

/** The statement that computes all the rows of the view */
std::string insert_statement(const Mview_def &def)
{
  std::string sql= "INSERT INTO " + qualified(def.db, def.name) + " (";
  if (!def.is_aggregate)
    sql+= def.detail_columns + ") " + def.detail_select;
  else
  {
    std::string select;
    for (size_t i= 0; i < def.group_exprs.size(); i++)
    {
      sql+= quote(def.view_group_columns[i]) + ", ";
      select+= def.group_exprs[i] + ", ";
    }
    sql+= quote(def.count_column);
    select+= "count(0)";
    for (const Mview_agg_state &state : def.states)
    {
      sql+= ", " + quote(state.column);
      select+= ", " + state.full_sql;
    }
    sql+= ") SELECT " + select;
  }
  sql+= " " + def.from_sql;
  if (!def.where_sql.empty())
    sql+= " WHERE " + def.where_sql;
  for (size_t i= 0; i < def.group_exprs.size(); i++)
    sql+= (i ? ", " : " GROUP BY ") + def.group_exprs[i];
  return sql;
}

/** The end of the binary log; an empty file name if there is none */
void binlog_end(std::string *file, uint64_t *position)
{
  file->clear();
  *position= 0;
#ifdef HAVE_REPLICATION
  if (mysql_bin_log.is_open())
  {
    LOG_INFO info;
    if (!mysql_bin_log.get_current_log(&info))
    {
      *file= info.log_file_name + dirname_length(info.log_file_name);
      *position= info.pos;
    }
  }
#endif
}

/**
  Fill the view. The base tables are locked against changes, so the end of
  the binary log is the position as of which the view is exact.
*/
bool populate(Internal_session *session, const Mview_def &def, bool empty)
{
  if (!empty &&
      session->run("DELETE FROM " + qualified(def.db, def.name)))
    return true;
  if (def.is_aggregate)
  {
    const std::string table= qualified(def.db, def.state_name);
    std::string file;
    uint64_t position;
    binlog_end(&file, &position);
    if ((!empty && session->run("DELETE FROM " + table)) ||
        session->run("INSERT INTO " + table + " (binlog_file, binlog_pos) "
                     "VALUES (" + string_literal(file) + ", " +
                     std::to_string(position) + ")"))
      return true;
  }
  return session->run(insert_statement(def));
}

/** Is a DELETE and INSERT that failed rolled back */
bool is_transactional(const Mview_def &def)
{
  return !strcasecmp(def.engine.c_str(), "InnoDB");
}

bool check_statement(THD *thd)
{
  if (thd->locked_tables_mode)
  {
    my_error(ER_LOCK_OR_ACTIVE_TRANSACTION, MYF(0));
    return true;
  }
  return false;
}

/** The end of every statement that succeeded */
bool finish(THD *thd)
{
  mview_registry_version.fetch_add(1);
  if (write_bin_log(thd, true, thd->query(), thd->query_length()))
    return true;
  my_ok(thd);
  return false;
}

/**
  Refuse a view that this server could never maintain. A replica and
  the output of mariadb-binlog accept it: how the server of the statement
  stores its binary log does not matter here.
*/
bool check_refresh_mode(THD *thd, Mview_refresh_mode mode)
{
  if (mode != Mview_refresh_mode::SYNCHRONOUS || !opt_binlog_engine_hton ||
      thd->slave_thread || thd->variables.pseudo_slave_mode)
    return false;
  my_error(ER_MVIEW_BINLOG_IN_ENGINE, MYF(0));
  return true;
}

/** Don't let SYNCHRONOUS pass silently if nothing maintains the view */
void warn_not_maintained(THD *thd, Mview_refresh_mode mode)
{
  if (mode != Mview_refresh_mode::SYNCHRONOUS)
    return;
  const char *problem= mview_binlog_problem();
  if (!problem && !mview_maintainer_running)
    problem= "the plugin MVIEW_REFRESH is not running";
  if (problem)
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN,
                        ER_MVIEW_NOT_MAINTAINED,
                        ER_THD(thd, ER_MVIEW_NOT_MAINTAINED), problem);
}

/** Drop the tables of a CREATE that failed; its error is kept */
void drop_after_error(THD *thd, const std::deque<Mview_def> &defs)
{
  const killed_state killed= thd->killed;
  thd->killed= NOT_KILLED;
  {
    Internal_session session(thd);
    std::string tables;
    for (const Mview_def &def : defs)
    {
      tables+= (tables.empty() ? "" : ", ") + qualified(def.db, def.name);
      if (def.is_aggregate)
        tables+= ", " + qualified(def.db, def.state_name);
    }
    if (!tables.empty())
      session.end(session.run("DROP TABLE IF EXISTS " + tables, false));
  }
  if (killed != NOT_KILLED)
    thd->killed= killed;
}

/** Make the tables of a view, empty */
bool create_tables(THD *thd, const Mview_def &def, const Mview_build &build)
{
  std::string create= "CREATE TABLE " + qualified(def.db, def.name) + " (";
  std::string indexes;
  for (size_t i= 0; i < build.column_definitions.size(); i++)
    create+= (i ? ", " : "") + build.column_definitions[i];
  for (const std::string &index : build.index_definitions)
    indexes+= ", " + index;
  const std::string options= ") ENGINE=" + quote(def.engine);

  Internal_session session(thd);
  /*
    Without the secondary indexes if the engine refuses them (the length
    of a key depends on the row format, for example).
  */
  const bool res=
    ((indexes.empty() ||
      session.create_table(create + indexes + options, MVIEW_VIEW_TABLE, def,
                           false)) &&
     session.create_table(create + options, MVIEW_VIEW_TABLE, def)) ||
    (def.is_aggregate &&
     session.create_table("CREATE TABLE " +
                          qualified(def.db, def.state_name) +
                          " (binlog_file varchar(512) CHARACTER SET utf8mb4"
                          " COLLATE utf8mb4_bin NULL,"
                          " binlog_pos bigint unsigned NULL" + options,
                          MVIEW_STATE_TABLE, def));
  return session.end(res);
}

/** Put the definitions of the hidden views in the place of their tables */
void expand_definition(const std::deque<Mview_def> &hidden_views,
                       Mview_def *def)
{
  for (const Mview_def &hidden : hidden_views)
  {
    const std::string table= qualified(hidden.db, hidden.name);
    const std::string text= "(" + hidden.definition + ")";
    size_t at= 0;
    while ((at= def->definition.find(table, at)) != std::string::npos)
    {
      def->definition.replace(at, table.size(), text);
      at+= text.size();
    }
  }
}

/**
  CREATE MATERIALIZED VIEW: make the hidden views of the definition and then
  the view, all empty, and fill them in this order, while the base tables of
  all of them do not change.
*/
bool create_mview(THD *thd, TABLE_LIST *view, const LEX_CSTRING &engine,
                  Mview_refresh_mode mode)
{
  LEX *lex= thd->lex;
  const char *db= view->db.str, *name= view->table_name.str;
  std::vector<Mview_block> blocks;
  DBUG_ENTER("create_mview");

  if (check_statement(thd) || check_refresh_mode(thd, mode) ||
      collect_blocks(&lex->unit, NULL, &blocks))
    DBUG_RETURN(true);
  if (error_if_mysql50_prefix(name, ER_WRONG_TABLE_NAME))
    DBUG_RETURN(true);
  if (is_infoschema_db(&view->db) || is_perfschema_db(&view->db) ||
      view->db.streq(MYSQL_SCHEMA_NAME))
  {
    my_error(ER_DBACCESS_DENIED_ERROR, MYF(0), thd->security_ctx->priv_user,
             thd->security_ctx->priv_host, db);
    DBUG_RETURN(true);
  }
  if (check_access(thd, CREATE_ACL, db, &view->grant.privilege,
                   &view->grant.m_internal, 0, 0) ||
      check_grant(thd, CREATE_ACL, view, FALSE, 1, FALSE))
    DBUG_RETURN(true);
  /*
    Before any lock is taken: a user must not hold up or find out about
    tables that they cannot read.
  */
  for (TABLE_LIST *tl= lex->query_tables; tl; tl= tl->next_global)
  {
    if (!tl->derived && check_single_table_access(thd, SELECT_ACL, tl, FALSE))
      DBUG_RETURN(true);
  }
  if (check_db_dir_existence(db))
  {
    my_error(ER_BAD_DB_ERROR, MYF(0), db);
    DBUG_RETURN(true);
  }

  Mview_def common;
  common.db= db;
  common.refresh_mode= mode;
  common.epoch= next_epoch(0);
  common.unfilled= true;
  if (engine.str)
  {
    plugin_ref plugin= ha_resolve_by_name(thd, &engine, false);
    if (!plugin)
    {
      my_error(ER_UNKNOWN_STORAGE_ENGINE, MYF(0), engine.str);
      DBUG_RETURN(true);
    }
    common.engine= to_std(*plugin_name(plugin));
  }
  else
    common.engine= to_std(*hton_name(ha_default_handlerton(thd)));

  /* The names of the hidden views: as many as there may be */
  String_vector hidden_names;
  for (size_t i= 1; i < blocks.size(); i++)
  {
    hidden_names.push_back(name + (MVIEW_HIDDEN_SUFFIX + std::to_string(i)));
    if (state_table_name(hidden_names.back()).empty())
    {
      my_error(ER_TOO_LONG_IDENT, MYF(0), hidden_names.back().c_str());
      DBUG_RETURN(true);
    }
  }

  /* The base tables do not change until the views are filled */
  Mview_locks locks(thd);
  locks.add_view(db, name);
  for (const std::string &hidden : hidden_names)
    locks.add_view(db, hidden.c_str());
  for (const Mview_block &block : blocks)
  {
    for (TABLE_LIST *tl= block.unit->first_select()->table_list.first; tl;
         tl= tl->next_local)
    {
      if (!tl->derived)
        locks.add_read_only(tl->db.str, tl->table_name.str);
    }
  }
  if (locks.lock())
    DBUG_RETURN(true);

  if (table_exists(thd, view->db, view->table_name))
  {
    if (!lex->create_info.if_not_exists())
    {
      my_error(ER_TABLE_EXISTS_ERROR, MYF(0), name);
      DBUG_RETURN(true);
    }
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_NOTE,
                        ER_TABLE_EXISTS_ERROR,
                        ER_THD(thd, ER_TABLE_EXISTS_ERROR), name);
    DBUG_RETURN(finish(thd));
  }

  binlog_end(&common.filled_file, &common.filled_pos);
  std::deque<Mview_def> defs;           // that have their tables
  String_vector definitions;            // of defs, before their expansion
  bool res= false;
  {
    Definition_tables tables(lex, blocks);
    for (const Mview_block &block : blocks)
    {
      Mview_def def= common;
      Mview_build build;
      def.name= block.reader ? hidden_names[defs.size()] : name;
      if (block.reader)
        def.owner= name;
      tables.set_block(block);
      if ((res= analyse_definition(thd, block, defs, &def, &build)))
        break;
      const std::string definition= def.definition;
      if (block.reader)
      {
        /* The same query again, a common table expression mostly */
        size_t same= 0;
        while (same < defs.size() &&
               (definitions[same] != definition ||
                defs[same].user_columns != def.user_columns))
          same++;
        if (same < defs.size())
        {
          if ((res= !tables.set_hidden_view(block.reader, defs[same])))
            break;
          continue;
        }
      }
      else if (!defs.empty())
      {
        for (const Mview_def &hidden : defs)
          def.hidden_views.push_back(hidden.name);
        def.query_text= to_std(lex->create_view->select);
        def.query_db= to_std(thd->db);
        def.query_settings= mview_query_settings(thd);
      }
      for (const std::string *table : {&def.name, &def.state_name})
      {
        if (!table->empty() && table_exists(thd, view->db, to_lex(*table)))
        {
          my_error(ER_TABLE_EXISTS_ERROR, MYF(0), table->c_str());
          res= true;
        }
      }
      if (res)
        break;
      expand_definition(defs, &def);
      res= create_tables(thd, def, build);
      /* Also when it failed: the first of its tables may be there */
      defs.push_back(def);
      definitions.push_back(definition);
      if (res || (block.reader &&
                  (res= !tables.set_hidden_view(block.reader, defs.back()))))
        break;
    }
  }
  if (!res)
  {
    DEBUG_SYNC(thd, "mview_created_not_filled");
    Internal_session session(thd);
    for (const Mview_def &def : defs)
      res= res || populate(&session, def, true);
    res= session.end(res);
  }
  for (Mview_def &def : defs)
  {
    def.unfilled= false;
    res= res || store_frm_header(thd, def);
  }
  if (res)
  {
    drop_after_error(thd, defs);
    DBUG_RETURN(true);
  }
  {
    std::lock_guard<std::mutex> guard(mview_names.mutex);
    for (const Mview_def &def : defs)
      mview_names.names.emplace(def.db, def.name);
  }
  warn_not_maintained(thd, mode);
  DBUG_RETURN(finish(thd));
}

/** A hidden view is refreshed, altered and dropped with its owner only */
bool is_internal(THD *thd, const Mview_def &def)
{
  /* Not without the owner: a crash may have left the hidden view behind */
  if (def.owner.empty() ||
      mview_table_kind(thd, to_lex(def.db), to_lex(def.owner)) !=
      MVIEW_VIEW_TABLE)
    return false;
  my_error(ER_MVIEW_IS_INTERNAL, MYF(0), def.db.c_str(), def.name.c_str(),
           def.owner.c_str());
  return true;
}

/**
  Lock a view and its hidden views for a statement that changes them, and read
  their definitions: the hidden views first, in the order in which they are
  filled, the view last.
*/
bool open_view_tree(THD *thd, TABLE_LIST *view, Mview_locks *locks,
                    std::vector<Mview_def> *defs)
{
  Mview_def def;
  locks->add_view(view->db.str, view->table_name.str);
  if (locks->lock() || load_definition(thd, view, &def) ||
      is_internal(thd, def))
    return true;
  for (const std::string &hidden : def.hidden_views)
    locks->add_view(def.db.c_str(), hidden.c_str());
  if (locks->lock())
    return true;
  for (const std::string &hidden : def.hidden_views)
  {
    const LEX_CSTRING db= to_lex(def.db), name= to_lex(hidden);
    TABLE_LIST tl;
    tl.init_one_table(&db, &name, NULL, TL_READ);
    defs->emplace_back();
    if (load_definition(thd, &tl, &defs->back()))
      return true;
  }
  defs->push_back(def);
  return false;
}

/* ------------------------------------------------------------------ */
/* Loading the views for their maintenance                             */
/* ------------------------------------------------------------------ */

/** Add the views of the data directory to mview_names */
void scan_data_directory(THD *thd)
{
  MY_DIR *databases= my_dir(mysql_data_home, MYF(MY_WANT_STAT | MY_DONT_SORT));
  if (!databases)
    return;
  for (size_t i= 0; i < databases->number_of_files; i++)
  {
    const FILEINFO *dir= databases->dir_entry + i;
    if (dir->name[0] == '.' || !MY_S_ISDIR(dir->mystat->st_mode) ||
        is_in_ignore_db_dirs_list(dir->name))
      continue;
    char path[FN_REFLEN + 1], db[SAFE_NAME_LEN + 1], name[SAFE_NAME_LEN + 1];
    strxnmov(path, sizeof(path) - 1, mysql_data_home, "/", dir->name, NullS);
    const size_t db_length= filename_to_tablename(dir->name, db, sizeof(db));
    MY_DIR *files= my_dir(path, MYF(MY_DONT_SORT));
    if (!files)
      continue;
    for (size_t f= 0; f < files->number_of_files; f++)
    {
      char file[FN_REFLEN + 1];
      strmake(file, files->dir_entry[f].name, sizeof(file) - 1);
      char *ext= strrchr(file, FN_EXTCHAR);
      if (!ext || strcmp(ext, reg_ext) || is_prefix(file, tmp_file_prefix))
        continue;
      *ext= 0;
      const size_t length= filename_to_tablename(file, name, sizeof(name));
      if (mview_table_kind(thd, {db, db_length}, {name, length}) ==
          MVIEW_VIEW_TABLE)
        mview_names.names.emplace(db, name);
    }
    my_dirend(files);
  }
  my_dirend(databases);
}

/** Does an error that kept a table from being opened go away by itself */
bool try_again(THD *thd)
{
  switch (thd->get_stmt_da()->sql_errno()) {
  case ER_LOCK_WAIT_TIMEOUT:
  case ER_LOCK_DEADLOCK:
  case ER_QUERY_INTERRUPTED:
  case ER_CONNECTION_KILLED:
  case ER_SERVER_SHUTDOWN:
  case ER_STATEMENT_TIMEOUT:
    return true;
  default:
    return thd->killed != NOT_KILLED;
  }
}

/**
  Describe a table and, as far as they matter, the tables whose changes
  cascade to it.

  @param[out] problem  why the table cannot be used
  @retval true  error: try again
*/
bool describe_table(THD *thd, const Mview_table_name &name,
                    Mview_base_tables *tables, std::string *problem)
{
  if (tables->find(name) != tables->end())
    return false;
  const LEX_CSTRING db= to_lex(name.first), table_name= to_lex(name.second);
  TABLE_LIST tl;
  tl.init_one_table(&db, &table_name, NULL, TL_READ);
  TABLE *table= open_n_lock_single_table(thd, &tl, TL_READ,
                                         MYSQL_OPEN_IGNORE_FLUSH);
  if (!table)
  {
    const bool res= thd->is_error() && try_again(thd);
    if (!res)
    {
      *problem= thd->is_error() ? thd->get_stmt_da()->message() :
                                  "a base table cannot be opened";
      thd->clear_error();
    }
    close_thread_tables(thd);
    return res;
  }

  Mview_base_table base;
  base.engine= to_std(*hton_name(table->file->partition_ht()));
  base.null_bits.resize((table->s->fields + 7) / 8);
  for (uint i= 0; i < table->s->fields; i++)
  {
    const Field *field= table->field[i];
    const Binlog_type_info info= field->binlog_type_info();
    base.columns.push_back(to_std(field->field_name));
    base.is_unsigned.push_back(field->is_unsigned());
    base.collations.push_back((info.m_cs ? info.m_cs : field->charset())->
                              number);
    /* As Table_map_log_event::save_field_metadata() */
    base.binlog_types.push_back(info.m_type_code);
    if (info.m_metadata_size >= 1)
      base.binlog_metadata.push_back((uchar) (info.m_metadata & 0xff));
    if (info.m_metadata_size == 2)
      base.binlog_metadata.push_back((uchar) (info.m_metadata >> 8));
    if (field->maybe_null())
      base.null_bits[i / 8]|= (uchar) (1 << (i % 8));
  }
  List<FOREIGN_KEY_INFO> foreign_keys;
  table->file->get_foreign_key_list(thd, &foreign_keys);
  List_iterator_fast<FOREIGN_KEY_INFO> it(foreign_keys);
  while (const FOREIGN_KEY_INFO *fk= it++)
  {
    Mview_cascade cascade;
    cascade.on_update= fk->update_method >= FK_OPTION_CASCADE;
    cascade.on_delete= fk->delete_method >= FK_OPTION_CASCADE;
    if (!cascade.on_update && !cascade.on_delete)
      continue;
    cascade.parent= {to_std(*fk->referenced_db),
                     to_std(*fk->referenced_table)};
    List_iterator_fast<LEX_CSTRING>
      columns(const_cast<FOREIGN_KEY_INFO*>(fk)->referenced_fields);
    while (const LEX_CSTRING *column= columns++)
      cascade.parent_columns.push_back(to_std(*column));
    base.cascades.push_back(cascade);
  }
  trans_commit_stmt(thd);
  close_thread_tables(thd);

  const std::vector<Mview_cascade> cascades= base.cascades;
  tables->emplace(name, std::move(base));
  for (const Mview_cascade &cascade : cascades)
  {
    /* A parent that does not exist (foreign_key_checks=0) has no changes */
    std::string ignored;
    if (describe_table(thd, cascade.parent, tables, &ignored))
      return true;
  }
  return false;
}

/** The positions of columns of a base table; true if one is gone */
bool find_columns(const Mview_base_table &base, const String_vector &names,
                  std::vector<unsigned> *ordinals)
{
  for (const std::string &name : names)
  {
    size_t i= 0;
    const Lex_ident_column column(to_lex(name));
    while (i < base.columns.size() && !column.streq(to_lex(base.columns[i])))
      i++;
    if (i == base.columns.size())
      return true;
    ordinals->push_back((unsigned) i);
  }
  return false;
}

} // namespace

/* ------------------------------------------------------------------ */
/* The interface to the server                                         */
/* ------------------------------------------------------------------ */

void mview_registry_changed()
{
  mview_registry_version.fetch_add(1);
}


std::string mview_query_settings(THD *thd)
{
  const system_variables &vars= thd->variables;
  return std::to_string((ulonglong) vars.sql_mode) + " " +
         std::to_string(vars.character_set_client->number) + " " +
         std::to_string(vars.collation_connection->number);
}


const char *mview_binlog_problem()
{
  if (opt_binlog_engine_hton)
    return "the binary log is not in files (--binlog-storage-engine)";
  if (!opt_bin_log || !mysql_bin_log.is_open())
    return "the binary log is not enabled (--log-bin)";
  if (global_system_variables.binlog_format != BINLOG_FORMAT_ROW)
    return "the global binlog_format is not ROW";
  return NULL;
}


bool mview_load_all(THD *thd, std::vector<Mview_def> *views,
                    Mview_base_tables *tables)
{
  DBUG_ENTER("mview_load_all");
  std::set<Mview_table_name> names;
  {
    std::lock_guard<std::mutex> guard(mview_names.mutex);
    if (!mview_names.scanned)
      scan_data_directory(thd);
    mview_names.scanned= true;
    names= mview_names.names;
  }
  for (const Mview_table_name &name : names)
  {
    /* CREATE and REFRESH have an exclusive lock: this waits for them */
    MDL_request request;
    MDL_REQUEST_INIT(&request, MDL_key::TABLE, name.first.c_str(),
                     name.second.c_str(), MDL_SHARED_HIGH_PRIO,
                     MDL_TRANSACTION);
    if (thd->mdl_context.acquire_lock(&request,
                                (double) thd->variables.lock_wait_timeout))
      DBUG_RETURN(true);
    const LEX_CSTRING db= to_lex(name.first), table_name= to_lex(name.second);
    if (mview_table_kind(thd, db, table_name) != MVIEW_VIEW_TABLE)
    {
      std::lock_guard<std::mutex> guard(mview_names.mutex);
      mview_names.names.erase(name);
      continue;
    }
    TABLE_LIST tl;
    tl.init_one_table(&db, &table_name, NULL, TL_READ);
    Mview_def def;
    if (load_definition(thd, &tl, &def))
    {
      if (try_again(thd))
        DBUG_RETURN(true);
      def= Mview_def();
      def.db= name.first;
      def.name= name.second;
      def.refresh_mode= Mview_refresh_mode::SYNCHRONOUS;
      def.problem= thd->get_stmt_da()->message();
      thd->clear_error();
      views->push_back(def);
      continue;
    }
    def.transactional= is_transactional(def);
    if (def.refresh_mode != Mview_refresh_mode::SYNCHRONOUS)
    {
      views->push_back(def);
      continue;
    }
    for (Mview_table &mt : def.tables)
    {
      const Mview_table_name base_table_name(mt.db, mt.table);
      if (describe_table(thd, base_table_name, tables, &def.problem))
        DBUG_RETURN(true);
      if (!def.problem.empty())
        break;
      const Mview_base_table &base= tables->at(base_table_name);
      if (find_columns(base, mt.pk_columns, &mt.pk_ordinals) ||
          find_columns(base, mt.ref_columns, &mt.ref_ordinals))
      {
        def.problem= "a column of " + mt.db + "." + mt.table +
                     " does not exist any more";
        break;
      }
      for (unsigned i : mt.pk_ordinals)
        mt.key_nullable|= (base.null_bits[i / 8] >> (i % 8)) & 1;
    }
    views->push_back(def);
  }
  DBUG_RETURN(false);
}


bool mview_def_from_share(const TABLE_SHARE *share, Mview_def *def,
                          std::string *reason)
{
  const LEX_CUSTRING &frm= share->mview_def;
  if (share->mview_kind != MVIEW_VIEW_TABLE)
  {
    *reason= "not a materialized view";
    return true;
  }
  if (frm.str[1] != MVIEW_FRM_FORMAT)
  {
    *reason= "unknown format";
    return true;
  }
  def->db= to_std(share->db);
  def->name= to_std(share->table_name);
  def->refresh_mode= frm.str[2] ? Mview_refresh_mode::SYNCHRONOUS :
                                  Mview_refresh_mode::MANUAL;
  def->unfilled= frm.str[3] & MVIEW_FRM_FLAG_UNFILLED;
  def->epoch= uint8korr(frm.str + 4);
  if (deserialize((const char*) frm.str + MVIEW_FRM_HEADER_SIZE,
                  frm.length - MVIEW_FRM_HEADER_SIZE, def))
  {
    *reason= "damaged";
    return true;
  }
  return false;
}


/*
  This does not put the table into the table definition cache and does not
  discover it: DROP, RENAME and others ask about tables that they would not
  open otherwise.
*/
Mview_table_kind mview_table_kind(THD *thd, const LEX_CSTRING &db,
                                  const LEX_CSTRING &table_name)
{
  Mview_table_kind kind= MVIEW_NOT_A_MVIEW;
  TDC_element *element= tdc_lock_share(thd, db.str, table_name.str);
  if (element && element != MY_ERRPTR)
  {
    kind= (Mview_table_kind) element->share->mview_kind;
    tdc_unlock_share(element);
    return kind;
  }

  char path[FN_REFLEN + 1];
  const uchar *frm= NULL;
  size_t length;
  build_table_filename(path, sizeof(path) - 1, db.str, table_name.str, "", 0);
  if (!readfrm(path, &frm, &length))
  {
    size_t value_length;
    if (const uchar *header= find_frm_header(const_cast<uchar*>(frm), length,
                                             &value_length))
      kind= (Mview_table_kind) header[0];
  }
  my_free(const_cast<uchar*>(frm));
  return kind;
}


bool mview_check_table_change(THD *thd, const LEX_CSTRING &db,
                              const LEX_CSTRING &table_name)
{
  if (thd->mview_maintenance ||
      mview_table_kind(thd, db, table_name) == MVIEW_NOT_A_MVIEW)
    return false;
  my_error(ER_MVIEW_IS_READ_ONLY, MYF(0), db.str, table_name.str);
  return true;
}


bool mview_check_table_drop(THD *thd, const LEX_CSTRING &db,
                            const LEX_CSTRING &table_name)
{
  if (thd->mview_maintenance)
    return false;
  switch (mview_table_kind(thd, db, table_name)) {
  case MVIEW_VIEW_TABLE:
    my_error(ER_MVIEW_USE_DROP_MVIEW, MYF(0), db.str, table_name.str);
    return true;
  case MVIEW_STATE_TABLE:
    my_error(ER_MVIEW_IS_READ_ONLY, MYF(0), db.str, table_name.str);
    return true;
  default:
    return false;
  }
}


bool mview_check_table_change(THD *thd, const TABLE_SHARE *share)
{
  if (!share->mview_kind || thd->mview_maintenance)
    return false;
  my_error(ER_MVIEW_IS_READ_ONLY, MYF(0), share->db.str,
           share->table_name.str);
  return true;
}


bool mview_show_create(THD *thd, const TABLE_SHARE *share, String *buffer)
{
  Mview_def def;
  std::string reason;
  if (mview_def_from_share(share, &def, &reason))
  {
    my_error(ER_MVIEW_BAD_METADATA, MYF(0), share->db.str,
             share->table_name.str, reason.c_str());
    return true;
  }
  std::string sql= "CREATE MATERIALIZED VIEW ";
  if (!thd->db.str || def.db != thd->db.str)
    sql+= quote(def.db) + ".";
  sql+= quote(def.name) + " (";
  for (size_t i= 0; i < def.user_columns.size(); i++)
    sql+= (i ? ", " : "") + quote(def.user_columns[i]);
  sql+= ") ENGINE=" + def.engine;
  sql+= def.refresh_mode == Mview_refresh_mode::SYNCHRONOUS ?
        " REFRESH SYNCHRONOUS" : " REFRESH MANUAL";
  sql+= " AS " + def.definition;
  buffer->length(0);
  buffer->set_charset(&my_charset_utf8mb4_general_ci);
  return buffer->append(sql.data(), sql.size());
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

bool Sql_cmd_create_mview::execute(THD *thd)
{
  LEX *lex= thd->lex;
  bool link_to_local;
  /* The first table of the statement is the view */
  TABLE_LIST *view= lex->unlink_first_table(&link_to_local);
  const bool res= create_mview(thd, view, engine, refresh_mode);
  lex->link_first_table_back(view, link_to_local);
  return res;
}


bool Sql_cmd_drop_mview::execute(THD *thd)
{
  TABLE_LIST *tables= thd->lex->query_tables;
  DBUG_ENTER("Sql_cmd_drop_mview::execute");
  if (check_statement(thd) ||
      check_table_access(thd, DROP_ACL, tables, FALSE, UINT_MAX, FALSE))
    DBUG_RETURN(true);

  Mview_locks locks(thd);
  for (TABLE_LIST *tl= tables; tl; tl= tl->next_global)
    locks.add_view(tl->db.str, tl->table_name.str);
  if (locks.lock())
    DBUG_RETURN(true);

  /* All the names are checked before anything is dropped */
  std::string drop_list;
  std::vector<Mview_table_name> hidden_views;
  auto add= [&](const std::string &db, const std::string &name)
  {
    drop_list+= (drop_list.empty() ? "" : ", ") + qualified(db, name);
    /* The state table goes with the view */
    const std::string state= state_table_name(name);
    if (!state.empty() &&
        mview_table_kind(thd, to_lex(db), to_lex(state)) == MVIEW_STATE_TABLE)
      drop_list+= ", " + qualified(db, state);
  };
  for (TABLE_LIST *tl= tables; tl; tl= tl->next_global)
  {
    if (mview_table_kind(thd, tl->db, tl->table_name) != MVIEW_VIEW_TABLE)
    {
      if (!thd->lex->if_exists() ||
          table_exists(thd, tl->db, tl->table_name))
        DBUG_RETURN(not_a_mview(tl->db, tl->table_name));
      push_warning_printf(thd, Sql_condition::WARN_LEVEL_NOTE,
                          ER_MVIEW_NOT_A_MVIEW,
                          ER_THD(thd, ER_MVIEW_NOT_A_MVIEW), tl->db.str,
                          tl->table_name.str);
      continue;
    }
    /* A view whose metadata cannot be read is dropped all the same */
    Mview_def def;
    if (!read_definition(thd, tl, &def, NULL, NULL))
    {
      if (is_internal(thd, def))
        DBUG_RETURN(true);
      for (const std::string &hidden : def.hidden_views)
      {
        locks.add_view(tl->db.str, hidden.c_str());
        hidden_views.emplace_back(to_std(tl->db), hidden);
      }
    }
    add(to_std(tl->db), to_std(tl->table_name));
  }
  if (locks.lock())
    DBUG_RETURN(true);
  for (const Mview_table_name &hidden : hidden_views)
  {
    if (mview_table_kind(thd, to_lex(hidden.first), to_lex(hidden.second)) ==
        MVIEW_VIEW_TABLE)
      add(hidden.first, hidden.second);
  }
  if (!drop_list.empty())
  {
    Internal_session session(thd);
    if (session.end(session.run("DROP TABLE " + drop_list)))
      DBUG_RETURN(true);
  }
  DBUG_RETURN(finish(thd));
}


bool Sql_cmd_refresh_mview::execute(THD *thd)
{
  TABLE_LIST *view= thd->lex->query_tables;
  DBUG_ENTER("Sql_cmd_refresh_mview::execute");
  if (check_statement(thd) ||
      check_table_access(thd, ALTER_ACL, view, FALSE, UINT_MAX, FALSE))
    DBUG_RETURN(true);

  Mview_locks locks(thd);
  std::vector<Mview_def> defs;
  if (open_view_tree(thd, view, &locks, &defs))
    DBUG_RETURN(true);
  uint64_t epoch= 0;
  for (const Mview_def &def : defs)
  {
    epoch= MY_MAX(epoch, def.epoch);
    for (const Mview_table &mt : def.tables)
      if (!mt.hidden)
        locks.add_read_only(mt.db.c_str(), mt.table.c_str());
  }
  if (locks.lock())
    DBUG_RETURN(true);

  epoch= next_epoch(epoch);
  std::string filled_file;
  uint64_t filled_pos;
  binlog_end(&filled_file, &filled_pos);
  for (Mview_def &def : defs)
  {
    def.epoch= epoch;
    def.filled_file= filled_file;
    def.filled_pos= filled_pos;
    def.refresh_mode= defs.back().refresh_mode;
    if (!is_transactional(def) && !def.unfilled)
    {
      /* An error leaves the view empty or half filled */
      def.unfilled= true;
      if (store_frm_header(thd, def))
        DBUG_RETURN(true);
    }
  }
  {
    Internal_session session(thd);
    bool res= false;
    for (const Mview_def &def : defs)
      res= res || populate(&session, def, false);
    if (session.end(res))
      DBUG_RETURN(true);
  }
  for (Mview_def &def : defs)
  {
    def.unfilled= false;
    if (store_frm_header(thd, def))
      DBUG_RETURN(true);
  }
  DBUG_RETURN(finish(thd));
}


bool Sql_cmd_alter_mview::execute(THD *thd)
{
  TABLE_LIST *view= thd->lex->query_tables;
  DBUG_ENTER("Sql_cmd_alter_mview::execute");
  if (check_statement(thd) ||
      check_table_access(thd, ALTER_ACL, view, FALSE, UINT_MAX, FALSE))
    DBUG_RETURN(true);

  Mview_locks locks(thd);
  std::vector<Mview_def> defs;
  if (check_refresh_mode(thd, m_mode) ||
      open_view_tree(thd, view, &locks, &defs))
    DBUG_RETURN(true);
  uint64_t epoch= 0;
  for (const Mview_def &def : defs)
    epoch= MY_MAX(epoch, def.epoch);
  epoch= next_epoch(epoch);
  for (Mview_def &def : defs)
  {
    def.refresh_mode= m_mode;
    def.epoch= epoch;
    if (store_frm_header(thd, def))
      DBUG_RETURN(true);
  }
  warn_not_maintained(thd, m_mode);
  DBUG_RETURN(finish(thd));
}

/* ------------------------------------------------------------------ */
/* Which views are current                                             */
/* ------------------------------------------------------------------ */

static struct
{
  std::mutex mutex;
  std::vector<Mview_maintained> views;
} mview_maintained;

/*
  A position in the binary log as one number: the number of the file and the
  offset. 0: not known.
*/
static std::atomic<uint64_t> mview_applied_position{0};
static std::atomic<uint64_t> mview_applied_reset_count{0};

static uint64_t binlog_position(const char *file, uint64_t pos)
{
  const char *dot= strrchr(file, '.');
  return dot ? (uint64_t) strtoull(dot + 1, NULL, 10) << 40 | pos : 0;
}


void mview_set_maintained(std::vector<Mview_maintained> views)
{
  std::lock_guard<std::mutex> guard(mview_maintained.mutex);
  if (mview_maintained.views == views)
    return;
  mview_maintained.views= std::move(views);
  mview_maintained_version.fetch_add(1);
}


bool mview_is_maintained(const std::string &db, const std::string &name,
                         uint64_t epoch)
{
  std::lock_guard<std::mutex> guard(mview_maintained.mutex);
  for (const Mview_maintained &view : mview_maintained.views)
    if (view.epoch == epoch && view.name == name && view.db == db)
      return true;
  return false;
}


void mview_set_applied_position(const std::string &file, uint64_t pos,
                                uint64_t reset_count)
{
  if (mview_applied_reset_count != reset_count)
  {
    mview_applied_position= 0;
    mview_applied_reset_count= reset_count;
  }
  mview_applied_position= file.empty() ? 0 : binlog_position(file.c_str(),
                                                             pos);
}


void mview_note_commit(THD *thd, const char *file, uint64_t pos)
{
  thd->mview_commit_position= binlog_position(file, pos);
  thd->mview_commit_reset_count= mysql_bin_log.get_reset_master_count();
}


bool mview_session_is_applied(THD *thd)
{
  if (!thd->mview_commit_position)
    return true;
  const uint64_t applied= mview_applied_position;
  const uint64_t reset_count= mview_applied_reset_count;
  /* After RESET MASTER the position starts again, after it was unknown */
  if (!applied || mview_applied_position < applied ||
      reset_count != mysql_bin_log.get_reset_master_count())
    return false;
  /* All views are refreshed after RESET MASTER */
  if (thd->mview_commit_reset_count != reset_count)
    return true;
  /* The commit is the position where its transaction starts */
  return applied > thd->mview_commit_position;
}

/* ------------------------------------------------------------------ */
/* Query rewrite                                                       */
/* ------------------------------------------------------------------ */

static std::shared_mutex mview_rewriter_lock;
static std::atomic<Mview_rewriter*> mview_rewriter{NULL};

void mview_set_rewriter(Mview_rewriter *rewriter)
{
  std::unique_lock<std::shared_mutex> guard(mview_rewriter_lock);
  mview_rewriter= rewriter;
}


bool Mview_rewriter_guard::is_loaded()
{
  return unlikely(mview_rewriter.load(std::memory_order_relaxed) != NULL);
}


Mview_rewriter *Mview_rewriter_guard::acquire()
{
  mview_rewriter_lock.lock_shared();
  Mview_rewriter *rewriter= mview_rewriter;
  if (!rewriter)
    mview_rewriter_lock.unlock_shared();
  return rewriter;
}


void Mview_rewriter_guard::release()
{
  mview_rewriter_lock.unlock_shared();
}


bool mview_parse(THD *thd, const char *sql, size_t length, bool placeholders,
                 const std::function<void(LEX*)> &function)
{
  MEM_ROOT root;
  init_sql_alloc(key_memory_prepared_statement_main_mem_root, &root,
                 thd->variables.query_alloc_block_size, 0,
                 MYF(MY_THREAD_SPECIFIC));
  char *text= strmake_root(&root, sql, length);
  Parser_state parser_state;
  if (!text || parser_state.init(thd, text, length))
  {
    free_root(&root, MYF(0));
    return true;
  }
  parser_state.m_lip.stmt_prepare_mode= placeholders;
  parser_state.m_lip.multi_statements= false;

  Query_arena arena(&root, Query_arena::STMT_INITIALIZED), backup_arena;
  Query_arena *stmt_arena= thd->stmt_arena;
  thd->set_n_backup_active_arena(&arena, &backup_arena);
  thd->stmt_arena= &arena;
  LEX *old_lex= thd->lex;
  const THD::used_t used= thd->used;
  Diagnostics_area *da= thd->get_stmt_da();
  Diagnostics_area parse_da(thd->query_id, false, true);
  thd->set_stmt_da(&parse_da);
  bool res;
  {
    LEX lex;
    thd->lex= &lex;
    lex_start(thd);
    /* Parameters know their position in the text of the statement */
    const CSET_STRING query= thd->query_string;
    thd->set_query(text, length);
    res= parse_sql(thd, &parser_state, NULL) || thd->is_error();
    thd->set_query(query);
    thd->set_stmt_da(da);
    thd->used= used;
    if (!res)
      function(&lex);
    lex_end(&lex);
    delete lex.result;
    lex.result= NULL;
    thd->lex= old_lex;
  }
  thd->stmt_arena= stmt_arena;
  thd->restore_active_arena(&arena, &backup_arena);
  arena.free_items();
  free_root(&root, MYF(0));
  return res;
}


/** Parse a statement into thd->lex */
static bool parse_again(THD *thd, const char *sql, size_t length)
{
  Parser_state parser_state;
  char *text= thd->strmake(sql, length);
  if (!text || parser_state.init(thd, text, length))
    return true;
  parser_state.m_lip.multi_statements= false;
  thd->end_statement();
  lex_start(thd);
  return parse_sql(thd, &parser_state, NULL) || thd->is_error();
}


bool mview_rewrite_statement(THD *thd)
{
  Mview_rewrite rewrite;
  {
    Mview_rewriter_guard rewriter;
    Mview_rewrite_state state;
    if (!rewriter || !rewriter->may_rewrite(thd, &state) ||
        !rewriter->rewrite(thd, thd->lex, thd->query(), thd->query_length(),
                           false, &rewrite))
      return false;
    rewriter->executed();
  }
  if (parse_again(thd, rewrite.sql.data(), rewrite.sql.size()))
  {
    sql_print_error("The query on materialized views cannot be parsed (%s): "
                    "%s", thd->is_error() ? thd->get_stmt_da()->message() : "",
                    rewrite.sql.c_str());
    DBUG_ASSERT(0);
    thd->clear_error();
    return parse_again(thd, thd->query(), thd->query_length());
  }
  /* The query cache does not know the tables that are not read any more */
  thd->lex->safe_to_cache_query= 0;
  mview_note_rewritten(thd, rewrite.sql);
  return false;
}


void mview_note_rewritten(THD *thd, const std::string &sql)
{
  /* Not limited to the length of a formatted message */
  std::string text= ER_THD(thd, ER_MVIEW_QUERY_REWRITTEN);
  const size_t place= text.find("%s");
  if (place != std::string::npos)
    text.replace(place, 2, sql);
  push_warning(thd, Sql_condition::WARN_LEVEL_NOTE, ER_MVIEW_QUERY_REWRITTEN,
               text.c_str());
}
