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

} // namespace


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
