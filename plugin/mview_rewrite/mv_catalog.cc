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
  @file plugin/mview_rewrite/mv_catalog.cc

  Table definitions for the matching, read from the table definition cache.
*/

#include "mview_rewrite.h"
#include "field.h"
#include "handler.h"
#include "mdl.h"
#include "sql_base.h"
#include "table.h"
#include "table_cache.h"
#include "transaction.h"

namespace mv_rewrite {

int Table_info::find(const std::string &column) const
{
  const Lex_ident_column name(column.data(), column.size());
  for (size_t i= 0; i < columns.size(); i++)
  {
    if (name.streq(LEX_CSTRING{columns[i].name.data(),
                               columns[i].name.size()}))
      return static_cast<int>(i);
  }
  return -1;
}


bool Column_info::interchangeable(const Column_info &other) const
{
  if (tclass != other.tclass || zerofill || other.zerofill)
    return false;
  switch (tclass) {
  case Type_class::INT:
  case Type_class::DATE:
    return true;
  case Type_class::DECIMAL:
  case Type_class::DATETIME:
  case Type_class::TIMESTAMP:
    return decimals == other.decimals;
  default:
    return false;
  }
}

namespace {

std::string to_std(const LEX_CSTRING &str)
{
  return str.str ? std::string(str.str, str.length) : std::string();
}


Type_class type_class(const Field *field)
{
  if (!field->type_handler()->is_traditional_scalar_type())
    return Type_class::NONE;
  switch (field->real_type()) {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
    return Type_class::INT;
  case MYSQL_TYPE_DECIMAL:
  case MYSQL_TYPE_NEWDECIMAL:
    return Type_class::DECIMAL;
  case MYSQL_TYPE_FLOAT:
  case MYSQL_TYPE_DOUBLE:
    return Type_class::REAL;
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_VAR_STRING:
  case MYSQL_TYPE_STRING:
  case MYSQL_TYPE_VARCHAR_COMPRESSED:
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_LONG_BLOB:
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_BLOB_COMPRESSED:
    return Type_class::STRING;
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_NEWDATE:
    return Type_class::DATE;
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_DATETIME2:
    return Type_class::DATETIME;
  case MYSQL_TYPE_TIMESTAMP:
  case MYSQL_TYPE_TIMESTAMP2:
    return Type_class::TIMESTAMP;
  default:
    /*
      TIME, YEAR, ENUM, SET, BIT, GEOMETRY and the types of plugins: compared
      in ways the ranges do not model.
    */
    return Type_class::NONE;
  }
}


void read_table(const TABLE_SHARE *share, Table_info *info)
{
  info->version.assign(reinterpret_cast<const char*>(
                         share->tabledef_version.str),
                       share->tabledef_version.length);
  info->mview_table= share->mview_kind != 0;
  info->base_table= !share->is_view &&
                    share->table_type != TABLE_TYPE_SEQUENCE &&
                    share->table_category == TABLE_CATEGORY_USER &&
                    !share->versioned;

  for (uint i= 0; i < share->fields; i++)
  {
    const Field *field= share->field[i];
    if (field->invisible > INVISIBLE_USER)
      continue;
    Column_info c;
    c.name= to_std(field->field_name);
    c.tclass= type_class(field);
    c.nullable= field->real_maybe_null();      // it has no TABLE
    c.invisible= field->invisible == INVISIBLE_USER;
    c.decimals= field->decimals();
    c.zerofill= field->flags & ZEROFILL_FLAG;
    c.is_bit= field->type() == MYSQL_TYPE_BIT;
    c.is_enum= field->flags & (ENUM_FLAG | SET_FLAG);
    if (c.tclass == Type_class::STRING)
      c.charset= field->charset();
    info->columns.push_back(std::move(c));
  }

  for (uint k= 0; k < share->keys; k++)
  {
    const KEY *index= share->key_info + k;
    if (!(index->flags & HA_NOSAME) || index->without_overlaps ||
        index->algorithm == HA_KEY_ALG_LONG_HASH)
      continue;
    std::vector<std::string> key;
    bool usable= true;
    for (uint p= 0; p < index->user_defined_key_parts; p++)
    {
      const KEY_PART_INFO *part= index->key_part + p;
      if (part->key_part_flag & HA_PART_KEY_SEG)
        usable= false;
      key.push_back(to_std(share->field[part->fieldnr - 1]->field_name));
    }
    if (usable && !key.empty())
      info->unique_keys.push_back(std::move(key));
  }
}

} // namespace


/** The loader: open the table to ask the storage engine */
void Catalog::read_foreign_keys(Table_info *info)
{
  const LEX_CSTRING db= {info->db.data(), info->db.size()};
  const LEX_CSTRING name= {info->name.data(), info->name.size()};
  TABLE_LIST tl;
  tl.init_one_table(&db, &name, nullptr, TL_READ);
  if (TABLE *table= open_n_lock_single_table(m_thd, &tl, TL_READ,
                                             MYSQL_OPEN_IGNORE_FLUSH))
  {
    List<FOREIGN_KEY_INFO> list;
    table->file->get_foreign_key_list(m_thd, &list);
    List_iterator_fast<FOREIGN_KEY_INFO> it(list);
    while (FOREIGN_KEY_INFO *fk= it++)
    {
      Table_info::Foreign_key key;
      key.ref_db= to_std(*fk->referenced_db);
      key.ref_table= to_std(*fk->referenced_table);
      List_iterator_fast<LEX_CSTRING> columns(fk->foreign_fields);
      while (const LEX_CSTRING *column= columns++)
        key.columns.push_back(to_std(*column));
      List_iterator_fast<LEX_CSTRING> ref_columns(fk->referenced_fields);
      while (const LEX_CSTRING *column= ref_columns++)
        key.ref_columns.push_back(to_std(*column));
      if (!key.columns.empty() &&
          key.columns.size() == key.ref_columns.size())
        info->foreign_keys.push_back(std::move(key));
    }
  }
  m_thd->clear_error();
  trans_commit_stmt(m_thd);
  close_thread_tables(m_thd);
  (*m_load)[{info->db, info->name}]= {info->version, info->foreign_keys};
}


const Table_info *Catalog::get(const std::string &db, const std::string &table)
{
  const Table_name key(db, table);
  auto it= m_tables.find(key);
  if (it != m_tables.end())
    return it->second.get();

  std::unique_ptr<Table_info> info;
  const LEX_CSTRING db_name= {db.data(), db.size()};
  const LEX_CSTRING table_name= {table.data(), table.size()};
  TABLE_LIST tl;
  tl.init_one_table(&db_name, &table_name, nullptr, TL_READ);
  MDL_REQUEST_INIT(&tl.mdl_request, MDL_key::TABLE, db.c_str(), table.c_str(),
                   MDL_SHARED, MDL_EXPLICIT);
  /* A failed read is not an error of the statement. */
  Dummy_error_handler error_handler;
  m_thd->push_internal_handler(&error_handler);
  const bool failed= m_load ?
    m_thd->mdl_context.acquire_lock(&tl.mdl_request,
                          (double) m_thd->variables.lock_wait_timeout) :
    m_thd->mdl_context.try_acquire_lock(&tl.mdl_request);
  if (!failed && tl.mdl_request.ticket)
  {
    if (TABLE_SHARE *share= tdc_acquire_share(m_thd, &tl,
                                              GTS_TABLE | GTS_VIEW))
    {
      info.reset(new Table_info);
      info->db= db;
      info->name= table;
      read_table(share, info.get());
      tdc_release_share(share);
    }
    m_thd->mdl_context.release_lock(tl.mdl_request.ticket);
  }
  m_thd->pop_internal_handler();

  if (info && info->base_table && !info->mview_table)
  {
    if (m_load)
      read_foreign_keys(info.get());
    else if (m_known)
    {
      auto known= m_known->find(key);
      if (known != m_known->end())
      {
        if (known->second.version == info->version)
          info->foreign_keys= known->second.keys;
        else
          m_outdated= true;
      }
    }
  }
  if (!info)
    m_incomplete= true;
  const Table_info *result= info.get();
  m_tables.emplace(key, std::move(info));
  return result;
}

} // namespace mv_rewrite
