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

#ifndef SQL_SQL_MVIEW_INCLUDED
#define SQL_SQL_MVIEW_INCLUDED

/**
  @file sql/sql_mview.h

  The statements of materialized views, their metadata in the .frm file and
  the guard that keeps ordinary DML and DDL away from their tables.
*/

#include "mview.h"
#include "sql_class.h"
#include "sql_cmd.h"

struct TABLE_LIST;
struct TABLE_SHARE;
class String;

/** What a base table is to the materialized view machinery */
enum Mview_table_kind
{
  MVIEW_NOT_A_MVIEW= 0,
  MVIEW_VIEW_TABLE= 1,   ///< The table that holds the view's rows
  MVIEW_STATE_TABLE= 2   ///< The binlog position table of an aggregate view
};

/*
  The value of EXTRA2_MVIEW in the .frm file: a header of fixed size, that
  REFRESH and ALTER rewrite in place, and the serialized Mview_def.

    1 byte   Mview_table_kind
    1 byte   format version
    1 byte   Mview_refresh_mode
    1 byte   flags
    8 bytes  epoch

  The first field of the Mview_def is Mview_def::filled_file and filled_pos,
  see serialize_filled(). It is of fixed size as well, and REFRESH rewrites
  it. The views of older versions do not have it.
*/
#define MVIEW_FRM_HEADER_SIZE 12
#define MVIEW_FRM_FORMAT 1
#define MVIEW_FRM_FLAG_UNFILLED 1

/**
  Read the metadata of a materialized view from its TABLE_SHARE.
  @param[out] reason  why it could not be read
  @retval true  not a materialized view or broken metadata (not reported)
*/
bool mview_def_from_share(const TABLE_SHARE *share, Mview_def *def,
                          std::string *reason);

/**
  Refuse a statement of a user that would change a table of a materialized
  view. The caller holds a metadata lock on the table.
  @retval true  refused, the error is reported
*/
bool mview_check_table_change(THD *thd, const LEX_CSTRING &db,
                              const LEX_CSTRING &table_name);
bool mview_check_table_change(THD *thd, const TABLE_SHARE *share);

/** As above for DROP TABLE */
bool mview_check_table_drop(THD *thd, const LEX_CSTRING &db,
                            const LEX_CSTRING &table_name);

/** The kind of a table that is not open */
Mview_table_kind mview_table_kind(THD *thd, const LEX_CSTRING &db,
                                  const LEX_CSTRING &table_name);

/** SHOW CREATE MATERIALIZED VIEW of an opened view table */
bool mview_show_create(THD *thd, const TABLE_SHARE *share, String *buffer);


class Sql_cmd_create_mview: public Sql_cmd
{
public:
  LEX_CSTRING engine;
  Mview_refresh_mode refresh_mode;
  Sql_cmd_create_mview(const LEX_CSTRING &engine_arg, Mview_refresh_mode mode)
   :engine(engine_arg), refresh_mode(mode)
  {}
  enum_sql_command sql_command_code() const override
  { return SQLCOM_CREATE_MATERIALIZED_VIEW; }
  bool execute(THD *thd) override;
};


class Sql_cmd_drop_mview: public Sql_cmd
{
public:
  enum_sql_command sql_command_code() const override
  { return SQLCOM_DROP_MATERIALIZED_VIEW; }
  bool execute(THD *thd) override;
};


class Sql_cmd_refresh_mview: public Sql_cmd
{
public:
  enum_sql_command sql_command_code() const override
  { return SQLCOM_REFRESH_MATERIALIZED_VIEW; }
  bool execute(THD *thd) override;
};


class Sql_cmd_alter_mview: public Sql_cmd
{
  Mview_refresh_mode m_mode;
public:
  explicit Sql_cmd_alter_mview(Mview_refresh_mode mode) :m_mode(mode) {}
  enum_sql_command sql_command_code() const override
  { return SQLCOM_ALTER_MATERIALIZED_VIEW; }
  bool execute(THD *thd) override;
};

#endif /* SQL_SQL_MVIEW_INCLUDED */
