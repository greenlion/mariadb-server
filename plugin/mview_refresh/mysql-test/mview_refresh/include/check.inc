# Compare a materialized view with its SELECT when the daemon is done
#
# $mview           the name of the view
# $mview_select    its SELECT
# $mview_columns   optional, the columns to compare: for values that are not
#                  exact
# $mview_no_rows   optional, do not print the number of rows

--source ../include/wait.inc
--disable_query_log
let $_mv_columns= *;
if ($mview_columns)
{
  let $_mv_columns= $mview_columns;
}
let $_mv_v= SELECT $_mv_columns FROM $mview;
let $_mv_s= SELECT $_mv_columns FROM ($mview_select) AS mvs_s;
let $_mv_missing= `SELECT COUNT(*) FROM (($_mv_s) EXCEPT ALL ($_mv_v)) AS a`;
let $_mv_extra= `SELECT COUNT(*) FROM (($_mv_v) EXCEPT ALL ($_mv_s)) AS b`;
if ($mview_no_rows)
{
  --echo $mview: $_mv_missing missing, $_mv_extra extra
}
if (!$mview_no_rows)
{
  let $_mv_rows= `SELECT COUNT(*) FROM $mview`;
  --echo $mview: $_mv_rows rows, $_mv_missing missing, $_mv_extra extra
}
let $_mv_wrong= `SELECT $_mv_missing + $_mv_extra`;
if ($_mv_wrong)
{
  --echo Missing in the view:
  eval ($_mv_s) EXCEPT ALL ($_mv_v) LIMIT 20;
  --echo Only in the view:
  eval ($_mv_v) EXCEPT ALL ($_mv_s) LIMIT 20;
  SHOW STATUS LIKE 'Mview_refresh%';
  --die The materialized view is wrong
}
--enable_query_log
