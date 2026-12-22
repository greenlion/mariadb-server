# Waits until the status variable Mview_refresh_state is $mview_state.
--disable_query_log
--let $wait_condition = SELECT VARIABLE_VALUE = '$mview_state' FROM information_schema.global_status WHERE VARIABLE_NAME = 'Mview_refresh_state'
--let $wait_timeout = 60
--source include/wait_condition.inc
--enable_query_log
