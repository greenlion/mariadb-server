/* Copyright (c) 2026, Justin Swanhart and contributors.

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
  @file plugin/mview_rewrite/mv_statement.cc

  Finds the query blocks of a statement that can be rewritten: the statement
  itself, or the queries in parentheses in its text (subqueries, derived
  tables, common table expressions, the parts of a UNION).
*/

#include "mview_rewrite.h"
#include "sql_cte.h"

namespace mv_rewrite {

namespace {

/** A "(SELECT ...)" in the text of the statement */
struct Query_text
{
  size_t start, end;            ///< With the parentheses
  unsigned first_param;         ///< Number of parameters in front of it
  bool is_table;                ///< After FROM, JOIN or AS
};

/** What the text of a statement has */
struct Text_scan
{
  std::vector<Query_text> queries;      ///< In the order of their start
  std::vector<size_t> params;           ///< Where the ? are
};

/**
  Find the queries in parentheses and the parameters.

  @param params  the statement may have parameters
  @returns  nullptr, or why the text cannot be used
*/
const char *scan_text(const char *text, size_t length, bool params,
                      Text_scan *scan)
{
  struct Open
  {
    size_t query;               ///< Index in scan->queries, or NONE
  };
  const size_t NONE= ~(size_t) 0;
  std::vector<Open> open;
  bool after_open= false;       ///< The last token was a (
  size_t open_at= 0;
  bool table_word= false, open_table= false;
  const char *hidden= "a comment that is executed, or optimizer hints";

  for (size_t i= 0; i < length;)
  {
    const char c= text[i];
    const char next= i + 1 < length ? text[i + 1] : 0;
    if (my_isspace(&my_charset_latin1, c))
    {
      i++;
      continue;
    }
    if (c == '#' || (c == '-' && next == '-' &&
                     (i + 2 >= length ||
                      my_isspace(&my_charset_latin1, text[i + 2]) ||
                      my_iscntrl(&my_charset_latin1, text[i + 2]))))
    {
      while (i < length && text[i] != '\n')
        i++;
      continue;
    }
    if (c == '/' && next == '*')
    {
      const char kind= i + 2 < length ? text[i + 2] : 0;
      if (kind == '!' || kind == '+' ||
          (kind == 'M' && i + 3 < length && text[i + 3] == '!'))
        return hidden;
      i+= 2;
      while (i + 1 < length && !(text[i] == '*' && text[i + 1] == '/'))
        i++;
      i+= 2;
      continue;
    }
    const bool first_in_parentheses= after_open;
    after_open= false;
    const bool after_table_word= table_word;
    table_word= false;
    if (c == '\'' || c == '"' || c == '`')
    {
      for (i++; i < length && text[i] != c; i++)
        if (text[i] == '\\' && c != '`')
          i++;
      i++;
    }
    else if (my_isalnum(&my_charset_latin1, c) || c == '_' || c == '$' ||
             (uchar) c >= 0x80)
    {
      const size_t start= i;
      while (i < length && (my_isalnum(&my_charset_latin1, text[i]) ||
                            text[i] == '_' || text[i] == '$' ||
                            (uchar) text[i] >= 0x80))
        i++;
      if (first_in_parentheses && i - start == 6 &&
          !strncasecmp(text + start, "select", 6))
      {
        open.back().query= scan->queries.size();
        scan->queries.push_back({open_at, 0,
                                 (unsigned) scan->params.size(),
                                 open_table});
      }
      const std::string word(text + start, i - start);
      table_word= !strcasecmp(word.c_str(), "from") ||
                  !strcasecmp(word.c_str(), "join") ||
                  !strcasecmp(word.c_str(), "as");
    }
    else
    {
      if (c == '(')
      {
        open.push_back({NONE});
        open_at= i;
        after_open= true;
        open_table= after_table_word;
      }
      else if (c == ')')
      {
        if (open.empty())
          return "its parentheses do not match";
        if (open.back().query != NONE)
          scan->queries[open.back().query].end= i + 1;
        open.pop_back();
      }
      else if (c == '?' && params)
        scan->params.push_back(i);
      i++;
    }
  }
  return open.empty() ? nullptr : "its parentheses do not match";
}


bool is_locking(const TABLE_LIST *tl)
{
  return tl->lock_type != TL_READ_DEFAULT && tl->lock_type != TL_READ &&
         tl->lock_type != TL_READ_HIGH_PRIORITY && tl->lock_type != TL_UNLOCK;
}


/** Why a statement cannot be rewritten, whatever its query blocks are */
const char *check_statement(LEX *lex)
{
  if (lex->sql_command != SQLCOM_SELECT)
    return "not a SELECT";
  if (lex->result || lex->exchange)
    return "SELECT ... INTO";
  if (lex->proc_list.elements)
    return "PROCEDURE";
  if (lex->limit_rows_examined)
    return "LIMIT ROWS EXAMINED";
  if (lex->stmt_var_list.elements)
    return "SET STATEMENT";
  for (const TABLE_LIST *tl= lex->query_tables; tl; tl= tl->next_global)
    if (is_locking(tl))
      return "locking reads";
  return nullptr;
}


/** The query block, if there is only one; the reason is given otherwise */
SELECT_LEX *single_block(LEX *lex, std::string *why)
{
  SELECT_LEX *sl= lex->first_select_lex();
  if (lex->unit.is_unit_op() || sl->next_select() ||
      lex->unit.fake_select_lex)
  {
    *why= "set operations";
    return nullptr;
  }
  if (lex->with_clauses_list)
  {
    *why= "WITH";
    return nullptr;
  }
  return sl;
}


std::string explain_prefix(const LEX *lex)
{
  if (lex->analyze_stmt)
    return lex->explain_json ? "ANALYZE FORMAT=JSON " : "ANALYZE ";
  if (!lex->describe)
    return "";
  if (lex->explain_json)
    return "EXPLAIN FORMAT=JSON ";
  if (lex->describe & DESCRIBE_EXTENDED2)
    return "EXPLAIN EXTENDED ALL ";
  if (lex->describe & DESCRIBE_EXTENDED)
    return "EXPLAIN EXTENDED ";
  if (lex->describe & DESCRIBE_PARTITIONS)
    return "EXPLAIN PARTITIONS ";
  return "EXPLAIN ";
}

/** Words that are folded: reserved ones, and names of aggregate functions in
    front of a parenthesis. Others may be names, which can be case sensitive. */
bool is_folded_word(const std::string &word, bool function)
{
  static const std::set<std::string> reserved=
  {
    "and", "as", "asc", "between", "by", "case", "cross", "desc", "distinct",
    "div", "else", "exists", "false", "from", "group", "in", "inner",
    "interval", "is", "join", "left", "like", "mod", "natural", "not", "null",
    "on", "or", "outer", "right", "select", "then", "true", "using", "when",
    "where", "with", "xor"
  };
  static const std::set<std::string> functions=
  {
    "avg", "bit_and", "bit_or", "bit_xor", "count", "group_concat", "max",
    "min", "std", "stddev", "stddev_pop", "stddev_samp", "sum", "var_pop",
    "var_samp", "variance"
  };
  return reserved.count(word) || (function && functions.count(word));
}


/** Take the words of EXPLAIN off the normalized text of a statement */
void remove_explain(std::string *text)
{
  static const std::set<std::string> words=
  {
    "explain", "describe", "desc", "analyze", "extended", "partitions", "all",
    "format", "=", "json", "traditional", "format=json", "format=traditional",
    "format=", "=json", "=traditional"
  };
  for (;;)
  {
    const size_t end= text->find(' ');
    if (end == std::string::npos)
      return;
    std::string word= text->substr(0, end);
    for (char &c : word)
      c= my_tolower(&my_charset_latin1, c);
    if (!words.count(word))
      return;
    text->erase(0, end + 1);
  }
}

} // namespace


bool normalize_text(const char *text, size_t length, std::string *result)
{
  bool space= false;
  result->clear();
  /* A token, or a character of one */
  const auto add= [&](const std::string &token)
  {
    if (space && !result->empty())
      *result+= ' ';
    space= false;
    *result+= token;
  };
  for (size_t i= 0; i < length;)
  {
    const char c= text[i];
    const char next= i + 1 < length ? text[i + 1] : 0;
    const size_t start= i;
    if (my_isspace(&my_charset_latin1, c))
    {
      space= true;
      i++;
    }
    else if (c == '#' || (c == '-' && next == '-' &&
                          (i + 2 >= length ||
                           my_isspace(&my_charset_latin1, text[i + 2]) ||
                           my_iscntrl(&my_charset_latin1, text[i + 2]))))
    {
      space= true;
      while (i < length && text[i] != '\n')
        i++;
    }
    else if (c == '/' && next == '*')
    {
      const char kind= i + 2 < length ? text[i + 2] : 0;
      if (kind == '!' || kind == '+' || kind == 'M')
        return true;
      space= true;
      i+= 2;
      while (i + 1 < length && !(text[i] == '*' && text[i + 1] == '/'))
        i++;
      i+= 2;
    }
    else if (c == '\'' || c == '"' || c == '`')
    {
      for (i++; i < length && text[i] != c; i++)
        if (text[i] == '\\' && c != '`')
          i++;
      i= MY_MIN(i + 1, length);
      add(std::string(text + start, i - start));
    }
    else if (my_isalnum(&my_charset_latin1, c) || c == '_' || c == '$' ||
             (uchar) c >= 0x80)
    {
      while (i < length && (my_isalnum(&my_charset_latin1, text[i]) ||
                            text[i] == '_' || text[i] == '$' ||
                            (uchar) text[i] >= 0x80))
        i++;
      const std::string word(text + start, i - start);
      std::string lower= word;
      for (char &l : lower)
        l= my_tolower(&my_charset_latin1, l);
      /* Every word is a name after a dot, and may be one after an @ */
      const char before= start ? text[start - 1] : 0;
      add(before != '.' && before != '@' &&
          is_folded_word(lower, i < length && text[i] == '(') ? lower : word);
    }
    else
    {
      add(std::string(1, c));
      i++;
    }
  }
  while (!result->empty() && (result->back() == ';' || result->back() == ' '))
    result->pop_back();
  return false;
}


/**
  A statement that is the query of a view with common table expressions or
  derived tables reads the view. The columns get the names that they have in
  the statement: the view has other ones if it was made with a list of columns,
  or if a name is there twice.
*/
static bool
rewrite_whole(THD *thd, LEX *lex, const char *text, size_t length,
              const Registry &registry, Catalog *catalog,
              const Options &options, Mview_rewrite *result,
              std::vector<std::string> *notes)
{
  std::string statement;
  if (registry.text_views.empty() || lex->param_list.elements ||
      normalize_text(text, length, &statement))
    return false;
  if (lex->describe || lex->analyze_stmt)
    remove_explain(&statement);
  std::string settings;
  for (const Text_view &view : registry.text_views)
  {
    if (statement != view.text)
      continue;
    const std::string name= quote(view.db) + "." + quote(view.name);
    const auto note= [&](const std::string &why)
    {
      if (options.trace)
        notes->push_back(name + ": " + why);
    };
    if (settings.empty())
      settings= mview_query_settings(thd);
    if (view.query_db != std::string(thd->db.str ? thd->db.str : "",
                                     thd->db.length) ||
        view.query_settings != settings)
    {
      note("the statement has the text of its query, but another default "
           "schema, sql_mode or character set");
      continue;
    }
    if (view.refresh_mode == Mview_refresh_mode::SYNCHRONOUS)
    {
      if (!mview_is_maintained(view.db, view.name, view.epoch))
      {
        note("not maintained now (the MVIEW_REFRESH daemon does not keep it "
             "current)");
        continue;
      }
      if (!options.sync_current)
      {
        note("the MVIEW_REFRESH daemon has not applied the last transaction of "
             "this session yet");
        continue;
      }
    }
    else if (!options.use_manual)
    {
      note("REFRESH MANUAL (see mview_rewrite_use_manual_views)");
      continue;
    }
    if (view.time_zone_dependent && !options.session_utc)
    {
      note("it has TIMESTAMP values, which are computed in UTC, and the time "
           "zone of the session is not UTC");
      continue;
    }

    /* The columns */
    std::string list;
    size_t column= 0;
    bool usable= true, ascii= true;
    List_iterator_fast<Item> it(lex->first_select_lex()->item_list);
    while (Item *item= it++)
    {
      if (item->type() == Item::FIELD_ITEM &&
          static_cast<Item_field*>(item)->field_name.str == star_clex_str.str)
        usable= false;
      if (!usable || !item->name.str || !item->name.length ||
          column >= view.columns.size())
      {
        usable= false;
        break;
      }
      const std::string as(item->name.str, item->name.length);
      list+= (column ? ", " : "") + quote(view.columns[column]) + " AS " +
             quote(as);
      column++;
    }
    if (!usable || column != view.columns.size())
    {
      note("the statement is its query, but the names of the columns are not "
           "known (SELECT *)");
      continue;
    }
    const std::string sql= explain_prefix(lex) + "SELECT " + list + " FROM " +
                           name;
    for (char c : sql)
      ascii&= (uchar) c < 0x80;
    if (!ascii && strncmp(thd->variables.character_set_client->cs_name.str,
                          "utf8", 4))
    {
      note("character_set_client is not UTF-8, and there are names that are "
           "not ASCII");
      continue;
    }

    /* The statement must be allowed as it is, and mean the base tables */
    std::vector<Mview_rewrite::Table> tables;
    std::set<std::pair<std::string, std::string>> names= view.tables;
    names.insert({view.db, view.name});
    for (const auto &table : names)
    {
      const Table_info *info= catalog->get(table.first, table.second);
      const std::string full= quote(table.first) + "." + quote(table.second);
      usable= false;
      if (!info)
        note("a table cannot be used now: " + full);
      else if (is_temporary(thd, table.first, table.second))
        note("the session has a temporary table with the name of " + full);
      else if (!can_select(thd, table.first, table.second))
        note("no SELECT privilege on " + full);
      else
        usable= true;
      if (!usable)
        break;
      tables.push_back({table.first, table.second, info->version});
    }
    if (!usable)
      continue;
    note("the statement is its query");
    result->sql= sql;
    result->params.clear();
    result->synchronous=
      view.refresh_mode == Mview_refresh_mode::SYNCHRONOUS;
    result->tables= std::move(tables);
    return true;
  }
  return false;
}


/**
  The queries in the statement are rewritten on their own, each as if it were
  a statement, and put in the text of the statement in the place of the
  originals. The rest of the statement is as it was.

  A query that reads a column of an outer query is not a statement of its
  own: the column is unknown in it and it is not rewritten. A table that has
  the name of a common table expression may be that one.
*/
static bool
rewrite_parts(THD *thd, LEX *lex, const char *text, size_t length,
              bool prepared, const Registry &registry, Catalog *catalog,
              const Options &options, Mview_rewrite *result,
              std::vector<std::string> *notes, Counters *counters)
{
  Text_scan scan;
  if (const char *why= scan_text(text, length, prepared, &scan))
  {
    if (options.trace)
      notes->push_back(std::string("the statement has ") + why);
    return false;
  }
  if (scan.queries.empty())
    return false;
  if (prepared && scan.params.size() != lex->param_list.elements)
    return false;

  std::set<std::string> ctes;
  if (lex->with_clauses_list)
    lex->with_clauses_list->for_each_name([&](const LEX_CSTRING &name)
      { ctes.insert(std::string(name.str, name.length)); });

  std::string sql;
  size_t at= 0;
  size_t param= 0;
  /* The text up to a position, with its parameters */
  const auto copy_to= [&](size_t end)
  {
    while (param < scan.params.size() && scan.params[param] < end)
    {
      sql.append(text + at, scan.params[param] - at);
      sql+= param_marker((unsigned) param);
      at= scan.params[param++] + 1;
    }
    sql.append(text + at, end - at);
    at= end;
  };

  for (const Query_text &query : scan.queries)
  {
    if (query.start < at)
      continue;                         // in one that is rewritten
    Block_rewrite block;
    bool rewritten= false;
    std::vector<std::string> block_notes;
    mview_parse(thd, text + query.start + 1, query.end - query.start - 2,
                prepared, [&](LEX *part)
    {
      std::string why;
      SELECT_LEX *sl= single_block(part, &why);
      if (const char *reason= sl ? check_statement(part) : nullptr)
      {
        why= reason;
        sl= nullptr;
      }
      if (!sl)
      {
        if (options.trace)
          block_notes.push_back("the query is not used: " + why);
        return;
      }
      const Block_context context= {part, query.first_param, &ctes,
                                     query.is_table};
      rewritten= rewrite_block(thd, context, sl, false, registry, catalog,
                               options, &block, &block_notes, counters);
    });
    for (const std::string &note : block_notes)
      notes->push_back("query at character " +
                       std::to_string(query.start + 1) + ": " + note);
    if (!rewritten)
      continue;
    copy_to(query.start);
    sql+= "(" + block.sql + ")";
    at= query.end;
    while (param < scan.params.size() && scan.params[param] < at)
      param++;
    result->synchronous|= block.synchronous;
    result->tables.insert(result->tables.end(), block.tables.begin(),
                          block.tables.end());
  }
  if (!at)
    return false;
  copy_to(length);
  result->sql= print_params(sql, &result->params);
  return true;
}


bool rewrite_statement(THD *thd, LEX *lex, const char *text, size_t length,
                       bool prepared, const Registry &registry,
                       Catalog *catalog, const Options &options,
                       Mview_rewrite *result, std::vector<std::string> *notes,
                       Counters *counters)
{
  if (const char *why= check_statement(lex))
  {
    if (options.trace)
      notes->push_back(std::string("the query is not used: ") + why);
    return false;
  }

  /* nothing to do if no view has a table of the statement */
  bool known= false;
  for (const TABLE_LIST *tl= lex->query_tables; tl && !known;
       tl= tl->next_global)
    known= tl->db.length && tl->table_name.length &&
           registry.id(std::string(tl->db.str, tl->db.length) + "." +
                       std::string(tl->table_name.str,
                                   tl->table_name.length)) >= 0;
  if (!known)
  {
    if (options.trace)
      notes->push_back("no materialized view has a table of the query");
    return false;
  }

  if (rewrite_whole(thd, lex, text, length, registry, catalog, options, result,
                    notes))
    return true;

  std::string why;
  if (SELECT_LEX *sl= single_block(lex, &why))
  {
    Block_rewrite block;
    /* The values of a prepared statement may be sent as they are */
    const Block_context context= {lex, 0, nullptr, !prepared};
    if (rewrite_block(thd, context, sl, true, registry, catalog, options,
                      &block, notes, counters))
    {
      result->sql= explain_prefix(lex) +
                   print_params(block.sql, &result->params);
      result->synchronous= block.synchronous;
      result->tables= std::move(block.tables);
      return true;
    }
  }
  else if (options.trace)
    notes->push_back("the query is not used: " + why);
  return rewrite_parts(thd, lex, text, length, prepared, registry, catalog,
                       options, result, notes, counters);
}

} // namespace mv_rewrite
