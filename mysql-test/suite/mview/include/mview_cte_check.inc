# Compare a materialized view with its defining SELECT, column by column: for
# floating point columns, the last digits of which depend on the order in which
# rows are added up.
#   $mv_view    the materialized view
#   $mv_select  the SELECT that defines it
#   $mv_names   names for the columns of both: c1, c2
#   $mv_values  expressions of these to compare: c1, ROUND(c2, 6)
--disable_query_log
--let $_mvc_query = WITH q ($mv_names) AS ($mv_select) SELECT $mv_values FROM q
--let $_mvc_view = WITH v ($mv_names) AS (SELECT * FROM $mv_view) SELECT $mv_values FROM v
--let $_mvc_diff = `SELECT COUNT(*) FROM ((SELECT * FROM ($_mvc_query) a EXCEPT ALL SELECT * FROM ($_mvc_view) b) UNION ALL (SELECT * FROM ($_mvc_view) c EXCEPT ALL SELECT * FROM ($_mvc_query) d)) AS mv_difference`
--let $_mvc_rows = `SELECT COUNT(*) FROM $mv_view`
--enable_query_log
--echo # $mv_view: $_mvc_rows rows, $_mvc_diff differ from the defining SELECT
