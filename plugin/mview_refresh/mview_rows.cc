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
  @file plugin/mview_refresh/mview_rows.cc

  Decodes the row images of row events into SQL literals:

    integers, YEAR, BIT, ENUM, SET   decimal digits
    DECIMAL                          decimal digits
    DOUBLE                           18 significant digits
    FLOAT                            9 significant digits; not "exact": it
                                     must not be used to find a row
    DATE, TIME, DATETIME             quoted strings
    TIMESTAMP                        FROM_UNIXTIME(seconds.microseconds)
    CHAR, VARCHAR, TEXT              _charset X'hex'
    BINARY, VARBINARY, BLOB,
    GEOMETRY, UUID, INET6, INET4     X'hex'

  COMPRESSED columns and the temporal types of before MySQL 5.6 are
  UNSUPPORTED.
*/

#define MYSQL_SERVER 1
#include <my_global.h>
#include "sql_priv.h"
#include "sql_class.h"
#include "log_event.h"
#include "rpl_utility.h"
#include "compat56.h"
#include "mview_rows.h"
#include <cmath>

namespace mview_refresh {

/*
  The rows are in protected members of Rows_log_event. A pointer to a member
  that is named through a derived class may be used on any object of the base
  class: no object of this class is ever made.
*/
struct Rows_event_peek: public Rows_log_event
{
  static const uchar *rows_begin(const Rows_log_event &e)
  { return e.*(&Rows_event_peek::m_rows_buf); }
  static const uchar *rows_end(const Rows_log_event &e)
  { return e.*(&Rows_event_peek::m_rows_end); }
};


void append_hex(std::string *out, const uchar *data, size_t length)
{
  static const char digits[]= "0123456789ABCDEF";
  out->reserve(out->size() + 2 * length + 1);
  for (size_t i= 0; i < length; i++)
  {
    out->push_back(digits[data[i] >> 4]);
    out->push_back(digits[data[i] & 15]);
  }
}


bool same_columns(const table_def &event, const Mview_base_table &table)
{
  std::vector<uchar> types= table.binlog_types;
  std::vector<uchar> metadata= table.binlog_metadata;
  std::vector<uchar> null_bits= table.null_bits;
  if (event.size() != types.size())
    return false;
  const table_def now(types.data(), (ulong) types.size(), metadata.data(),
                      (int) metadata.size(), null_bits.data(), 0, NULL, 0);
  for (ulong i= 0; i < event.size(); i++)
  {
    if (event.binlog_type(i) != now.binlog_type(i) ||
        event.field_metadata((uint) i) != now.field_metadata((uint) i))
      return false;
  }
  return true;
}


/** The length in bytes of a CHAR or BINARY column (as StringPack::unpack) */
static uint string_field_length(uint meta)
{
  return (((meta >> 4) & 0x300) ^ 0x300) + (meta & 0x00ff);
}


/** The size of a value in the row image; more than available if damaged */
static size_t value_size(const table_def &def, uint col, const uchar *ptr,
                         size_t available)
{
  if (def.type(col) == MYSQL_TYPE_STRING)
  {
    /* table_def::calc_field_size() knows only lengths of one byte */
    const size_t header= string_field_length(def.field_metadata(col)) > 255 ?
                         2 : 1;
    if (available < header)
      return available + 1;
    return header + (header == 1 ? *ptr : uint2korr(ptr));
  }
  return def.calc_field_size(col, const_cast<uchar*>(ptr), available);
}


/**
  @param pad_to  for BINARY(n), whose trailing 0x00 bytes are not in the row
                 image: the length of the column; 0 otherwise
*/
static bool string_literal(const uchar *data, size_t length, uint collation,
                           uint pad_to, std::string *out, std::string *why)
{
  if (collation == my_charset_bin.number)
  {
    out->append("X'");
    append_hex(out, data, length);
    for (size_t i= length; i < pad_to; i++)
      out->append("00");
    out->push_back('\'');
    return false;
  }
  const CHARSET_INFO *cs= get_charset(collation, MYF(0));
  if (!cs)
  {
    *why= "unknown collation " + std::to_string(collation);
    return true;
  }
  out->push_back('_');
  out->append(cs->cs_name.str, cs->cs_name.length);
  out->append(" X'");
  append_hex(out, data, length);
  out->push_back('\'');
  return false;
}


static void append_fraction(std::string *out, ulong usec, uint dec)
{
  char buf[16];
  if (!dec)
    return;
  snprintf(buf, sizeof(buf), ".%06lu", usec % 1000000UL);
  out->append(buf, 1 + MY_MIN(dec, 6));
}


/** The literal of a value that is not NULL */
static bool value_literal(const table_def &def, const Mview_base_table &table,
                          uint col, const uchar *ptr, size_t size,
                          std::string *out, bool *exact, std::string *why)
{
  const enum_field_types type= def.type(col);
  const uint meta= def.field_metadata(col);
  char buf[160];

  switch (type) {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
  case MYSQL_TYPE_ENUM:
  case MYSQL_TYPE_SET:
  {
    ulonglong value= 0;
    for (size_t i= 0; i < size; i++)
      value|= (ulonglong) ptr[i] << (8 * i);
    if (type == MYSQL_TYPE_ENUM || type == MYSQL_TYPE_SET ||
        table.is_unsigned[col])
      out->append(std::to_string(value));
    else
    {
      const uint shift= (uint) (64 - 8 * size);
      out->append(std::to_string((longlong) (value << shift) >> shift));
    }
    return false;
  }

  case MYSQL_TYPE_YEAR:
    out->append(std::to_string(*ptr ? 1900 + *ptr : 0));
    return false;

  case MYSQL_TYPE_NEWDECIMAL:
  {
    my_decimal dec;
    StringBuffer<DECIMAL_MAX_STR_LENGTH + 2> str;
    if (binary2my_decimal(0, ptr, &dec, meta >> 8, meta & 0xff) ||
        dec.to_string_native(&str, 0, 0, ' '))
    {
      *why= "a DECIMAL value cannot be decoded";
      return true;
    }
    out->append(str.ptr(), str.length());
    return false;
  }

  case MYSQL_TYPE_DOUBLE:
  case MYSQL_TYPE_FLOAT:
  {
    double value;
    if (type == MYSQL_TYPE_DOUBLE)
      float8get(value, ptr);
    else
    {
      float f;
      float4get(f, ptr);
      value= f;
      *exact= false;
    }
    if (!std::isfinite(value))
    {
      *why= "a value is not a finite number";
      return true;
    }
    snprintf(buf, sizeof(buf), type == MYSQL_TYPE_DOUBLE ? "%.17e" : "%.8e",
             value);
    out->append(buf);
    return false;
  }

  case MYSQL_TYPE_NEWDATE:
  {
    const uint32 v= uint3korr(ptr);
    snprintf(buf, sizeof(buf), "'%04u-%02u-%02u'", v >> 9, (v >> 5) & 15,
             v & 31);
    out->append(buf);
    return false;
  }

  case MYSQL_TYPE_TIME2:
  {
    MYSQL_TIME t;
    TIME_from_longlong_time_packed(&t, my_time_packed_from_binary(ptr, meta));
    snprintf(buf, sizeof(buf), "'%s%02u:%02u:%02u", t.neg ? "-" : "",
             t.day * 24 + t.hour, t.minute, t.second);
    out->append(buf);
    append_fraction(out, t.second_part, meta);
    out->push_back('\'');
    return false;
  }

  case MYSQL_TYPE_DATETIME2:
  {
    MYSQL_TIME t;
    TIME_from_longlong_datetime_packed(&t,
                                       my_datetime_packed_from_binary(ptr,
                                                                      meta));
    snprintf(buf, sizeof(buf), "'%04u-%02u-%02u %02u:%02u:%02u", t.year,
             t.month, t.day, t.hour, t.minute, t.second);
    out->append(buf);
    append_fraction(out, t.second_part, meta);
    out->push_back('\'');
    return false;
  }

  case MYSQL_TYPE_TIMESTAMP2:
  {
    struct my_timeval tv;
    my_timestamp_from_binary(&tv, ptr, meta);
    if (!tv.tv_sec && !tv.tv_usec)
    {
      out->append("'0000-00-00 00:00:00'");
      return false;
    }
    /*
      The sessions of the daemon are in UTC, where every date and time is one
      point in time.
    */
    snprintf(buf, sizeof(buf), "FROM_UNIXTIME(%lld.%06lu)",
             (longlong) tv.tv_sec, (ulong) tv.tv_usec);
    out->append(buf);
    return false;
  }

  case MYSQL_TYPE_BIT:
  {
    ulonglong value= 0;
    for (size_t i= 0; i < size; i++)
      value= (value << 8) | ptr[i];
    out->append(std::to_string(value));
    return false;
  }

  case MYSQL_TYPE_STRING:
  {
    const uint length= string_field_length(meta);
    const uint header= length > 255 ? 2 : 1;
    return string_literal(ptr + header, size - header, table.collations[col],
                          length, out, why);
  }

  case MYSQL_TYPE_VARCHAR:
  {
    const uint header= meta > 255 ? 2 : 1;
    return string_literal(ptr + header, size - header, table.collations[col],
                          0, out, why);
  }

  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_LONG_BLOB:
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_GEOMETRY:
    return string_literal(ptr + meta, size - meta, table.collations[col], 0,
                          out, why);

  default:
    *why= "column " + table.columns[col] + " has a type that is not supported";
    return true;
  }
}


/** Decode one row image and move *ptr behind it */
static bool decode_image(const table_def &def, const Mview_base_table &table,
                         const MY_BITMAP *present, uint width,
                         const std::vector<int> &slots, const uchar **ptr,
                         const uchar *end, std::vector<Cell> *cells,
                         std::string *why)
{
  const uchar *null_bits= *ptr;
  uint null_bit= 0;
  const uint null_bytes= (bitmap_bits_set(present) + 7) / 8;
  if ((size_t) (end - *ptr) < null_bytes)
    goto damaged;
  *ptr+= null_bytes;
  for (uint col= 0; col < width; col++)
  {
    if (!bitmap_is_set(present, col))
      continue;
    Cell *cell= slots[col] < 0 ? NULL : &(*cells)[slots[col]];
    const bool is_null= null_bits[null_bit / 8] & (1 << (null_bit % 8));
    null_bit++;
    if (is_null)
    {
      if (cell)
      {
        cell->state= Cell_state::SQL_NULL;
        cell->literal= "NULL";
      }
      continue;
    }
    const size_t size= value_size(def, col, *ptr, end - *ptr);
    if (size > (size_t) (end - *ptr))
      goto damaged;
    if (cell)
    {
      std::string reason;
      cell->state= Cell_state::VALUE;
      if (value_literal(def, table, col, *ptr, size, &cell->literal,
                        &cell->exact, &reason))
      {
        cell->state= Cell_state::UNSUPPORTED;
        cell->literal= reason;
      }
    }
    *ptr+= size;
  }
  return false;

damaged:
  *why= "a row event does not have the layout of the table";
  return true;
}


bool decode_rows(const table_def &def, const Mview_base_table &table,
                 Rows_log_event *ev, const std::vector<unsigned> &columns,
                 std::vector<Row_change> *rows, std::string *why)
{
  const uchar *ptr= Rows_event_peek::rows_begin(*ev);
  const uchar *end= Rows_event_peek::rows_end(*ev);
  const uint width= (uint) ev->get_width();
  const Log_event_type type= ev->get_general_type_code();

  if (!ev->is_valid() || width != def.size())
  {
    *why= "a row event does not have the layout of the table";
    return true;
  }
  std::vector<int> slots(width, -1);
  for (size_t i= 0; i < columns.size(); i++)
    slots[columns[i]]= (int) i;

  while (ptr < end)
  {
    Row_change row;
    if (type != WRITE_ROWS_EVENT)
    {
      row.before.resize(columns.size());
      if (decode_image(def, table, ev->get_cols(), width, slots, &ptr, end,
                       &row.before, why))
        return true;
    }
    if (type != DELETE_ROWS_EVENT)
    {
      row.after.resize(columns.size());
      if (decode_image(def, table, type == UPDATE_ROWS_EVENT ?
                                   ev->get_cols_ai() : ev->get_cols(),
                       width, slots, &ptr, end, &row.after, why))
        return true;
      if (type == UPDATE_ROWS_EVENT)
      {
        for (size_t i= 0; i < columns.size(); i++)
          if (row.after[i].state == Cell_state::ABSENT)
            row.after[i]= row.before[i];
      }
    }
    rows->push_back(std::move(row));
  }
  return false;
}

} // namespace mview_refresh
