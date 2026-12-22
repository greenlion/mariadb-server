# Wait until the daemon has applied the binary log up to its current end.
#
# $mview_wait_timeout  seconds, default 60

--disable_query_log
--disable_result_log
let $_mv_file= query_get_value(SHOW MASTER STATUS, File, 1);
let $_mv_pos= query_get_value(SHOW MASTER STATUS, Position, 1);
let $_mv_left= $mview_wait_timeout;
if (!$_mv_left)
{
  let $_mv_left= 60;
}
let $_mv_left= `SELECT $_mv_left * 20`;
let $_mv_done= 0;
while (!$_mv_done)
{
  let $_mv_applied= query_get_value(SHOW STATUS LIKE 'Mview_refresh_applied_binlog_file', Value, 1);
  let $_mv_applied_pos= query_get_value(SHOW STATUS LIKE 'Mview_refresh_applied_binlog_position', Value, 1);
  let $_mv_done= `SELECT SUBSTRING_INDEX('$_mv_applied', '.', -1) + 0 > SUBSTRING_INDEX('$_mv_file', '.', -1) + 0 OR ('$_mv_applied' = '$_mv_file' AND $_mv_applied_pos >= $_mv_pos)`;
  if (!$_mv_done)
  {
    dec $_mv_left;
    if (!$_mv_left)
    {
      --echo Timeout: applied $_mv_applied:$_mv_applied_pos, wanted $_mv_file:$_mv_pos
      --enable_result_log
      SHOW STATUS LIKE 'Mview_refresh%';
      SHOW MASTER STATUS;
      SHOW PROCESSLIST;
      --die The materialized views did not follow the binary log
    }
    --sleep 0.05
  }
}
--enable_result_log
--enable_query_log
