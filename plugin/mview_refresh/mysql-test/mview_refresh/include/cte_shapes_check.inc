# every view of cte_shapes.inc has the rows of its query
--let $mview_no_rows = 1
--let $_shape = 1
while ($_shape <= $shapes)
{
  --let $mview = s$_shape
  --let $mview_select = `SELECT @shape$_shape`
  --source ../include/check.inc
  inc $_shape;
}
--let $mview_no_rows = 0
