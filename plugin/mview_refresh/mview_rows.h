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

#ifndef MVIEW_ROWS_INCLUDED
#define MVIEW_ROWS_INCLUDED

/**
  @file plugin/mview_refresh/mview_rows.h

  Decodes the row images of row events into SQL literals.
*/

#include "mview.h"
#include <memory>

class Rows_log_event;
class table_def;

namespace mview_refresh {

enum class Cell_state : unsigned char
{
  ABSENT,      ///< The column is not in this row image
  SQL_NULL,    ///< literal is "NULL"
  VALUE,       ///< literal is an SQL literal of the value
  UNSUPPORTED  ///< No literal for this type; literal says why
};

/** One column of one row image */
struct Cell
{
  Cell_state state= Cell_state::ABSENT;
  /// False if the literal does not compare equal to the stored value (FLOAT)
  bool exact= true;
  std::string literal;
};

/**
  One changed row: the wanted columns of its before and after image. before
  is empty for an INSERT, after is empty for a DELETE.
*/
struct Row_change
{
  /// The transaction of the batch that the row belongs to
  unsigned trx= 0;
  std::vector<Cell> before;
  std::vector<Cell> after;

  bool has_old() const { return !before.empty(); }
  bool has_new() const { return !after.empty(); }
  size_t bytes() const
  {
    size_t res= sizeof(*this);
    for (const std::vector<Cell> *image : {&before, &after})
      for (const Cell &cell : *image)
        res+= sizeof(cell) + (cell.literal.capacity() > 15 ?
                              cell.literal.capacity() : 0);
    return res;
  }
};

/** Is the table of the row events the table as it is now */
bool same_columns(const table_def &event, const Mview_base_table &table);

/**
  Decode the rows of a row event, in the order of the event.

  In the after image of an UPDATE a column that was not logged
  (binlog_row_image) has not changed: it gets the value of the before image.

  @param columns    positions of the wanted columns; there is at least one
  @param[out] rows  the rows are appended
  @param[out] why   on failure, what could not be decoded
  @retval true  the rows can't be decoded; rows appended so far are useless
*/
bool decode_rows(const table_def &def, const Mview_base_table &table,
                 Rows_log_event *ev, const std::vector<unsigned> &columns,
                 std::vector<Row_change> *rows, std::string *why);

/** "0A1B" */
void append_hex(std::string *out, const unsigned char *data, size_t length);

} // namespace mview_refresh

#endif /* MVIEW_ROWS_INCLUDED */
