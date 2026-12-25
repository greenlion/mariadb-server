# Compare the views of fill_position.test, and print how many full refreshes
# there were since the last time: only if there were any with $refreshed
--let $mview = mv_sum
--let $mview_select = $q_sum
--source ../include/check.inc
--let $mview = mv_join
--let $mview_select = $q_join
--source ../include/check.inc
--let $mview = mv_nested
--let $mview_select = $q_nested
--source ../include/check.inc
--let $mview = mv_aria
--let $mview_select = $q_join
--source ../include/check.inc
--disable_query_log
--let $_now = query_get_value(SHOW GLOBAL STATUS LIKE 'Mview_refresh_full_refreshes', Value, 1)
if ($refreshed)
{
  eval SELECT $_now >= $refreshes + 4 AS all_refreshed;
}
if (!$refreshed)
{
  eval SELECT $_now - $refreshes AS full_refreshes;
}
--let $refreshes = $_now
--enable_query_log
