# Checks the views of mview_sync_agg_concurrent.test.  The number of rows
# depends on the interleaving of the writers, so only the differences are
# printed.
--let $mview_no_rows = 1
--let $mview = m_fast
--let $mview_select = $sel_fast
--source ../include/check.inc
--let $mview = m_one
--let $mview_select = $sel_one
--source ../include/check.inc
--let $mview = m_minmax
--let $mview_select = $sel_minmax
--source ../include/check.inc
--let $mview = m_join
--let $mview_select = $sel_join
--source ../include/check.inc
--let $mview = m_left
--let $mview_select = $sel_left
--source ../include/check.inc
--let $mview_no_rows = 0
