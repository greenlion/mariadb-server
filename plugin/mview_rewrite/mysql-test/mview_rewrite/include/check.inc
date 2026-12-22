# Run a statement with the rewrite and without it, check that both give the
# same rows, and show the rewritten statement.
#   $mvr_query    the statement
#   $mvr_ordered  1: the order of the rows is compared as well
#
# The statement is run
#   with the rewrite,
#   with the rewrite and every view tested (no filter tree): the rewrite must
#     be the same, as the filter tree only leaves out views that cannot match,
#   as a prepared statement, twice: it must be rewritten each time if the
#     direct one is,
#   without the rewrite.
#
# That is done in a session of its own, which gets the user, the database and
# the variables of the current one. (The statements before it must be
# committed, and temporary tables are not seen.)

--let CHECK_QUERY = $mvr_query
--let CHECK_ORDERED = $mvr_ordered
--let CHECK_USER = `SELECT SUBSTRING_INDEX(USER(), '@', 1)`
--let CHECK_DB = `SELECT DATABASE()`
--let CHECK_SESSION = `SELECT CONCAT('sql_mode=''', @@sql_mode, ''', time_zone=''', @@time_zone, ''', div_precision_increment=', @@div_precision_increment, ', mview_rewrite_use_manual_views=', @@mview_rewrite_use_manual_views, ', mview_rewrite_use_foreign_keys=', @@mview_rewrite_use_foreign_keys, ', mview_rewrite_partial=', @@mview_rewrite_partial, ', transaction_isolation=''', @@transaction_isolation, ''', character_set_client=', @@character_set_client, ', character_set_results=', @@character_set_client, ', collation_connection=', @@collation_connection)`
--echo $mvr_query;
perl;
  use strict;
  my $query= $ENV{CHECK_QUERY};
  my $file= "$ENV{MYSQLTEST_VARDIR}/tmp/mview_rewrite.$$";
  my $mark= "=== part ===";
  (my $quoted= $query) =~ s/([\\'])/\\$1/g;
  my $part= "SELECT '$mark';\n";
  open(my $in, '>', "$file.sql") or die $!;
  print $in "SET $ENV{CHECK_SESSION};\n",
            "SET mview_rewrite_enabled=ON, mview_rewrite_use_filter_tree=ON;\n",
            $part, "$query;\n", $part, "SHOW WARNINGS;\n",
            "SET mview_rewrite_use_filter_tree=OFF;\n",
            $part, "$query;\n", $part, "SHOW WARNINGS;\n",
            "SET mview_rewrite_use_filter_tree=ON;\n",
            "PREPARE mvr FROM '$quoted';\n",
            $part, "EXECUTE mvr;\n", $part, "SHOW WARNINGS;\n",
            $part, "EXECUTE mvr;\n", $part, "SHOW WARNINGS;\n",
            "SET mview_rewrite_enabled=OFF;\n",
            $part, "$query;\n", $part, "SHOW WARNINGS;\n";
  close($in);
  my $out= `$ENV{MYSQL} --user=$ENV{CHECK_USER} --batch --comments --column-names $ENV{CHECK_DB} < $file.sql 2>&1`;
  my $failed= $?;
  unlink("$file.sql");
  my (undef, @parts)= split(/^\Q$mark\E\n(?:\Q$mark\E\n)?/m, $out, -1);
  if ($failed || @parts != 10)
  {
    print STDERR "check.inc: $query\n$out";
    exit(1);
  }
  my (@rows, @notes, @others);
  while (@parts)
  {
    my ($head, @lines)= split(/^/m, shift(@parts));
    @lines= sort(@lines) unless $ENV{CHECK_ORDERED};
    push(@rows, join('', $head, @lines));
    my (undef, @warnings)= split(/^/m, shift(@parts));
    push(@notes, join('', map { /answered from materialized views: (.*)/s ? $1 : () } @warnings));
    push(@others, join('', grep { !/answered from materialized views: / } @warnings));
  }
  print $notes[0] eq '' ? "# not rewritten\n" : "# rewritten: $notes[0]";
  my @how= ('rewritten', 'without the filter tree', 'prepared', 'executed again');
  for my $i (0 .. 3)
  {
    print "# DIFFERENT ROWS, $how[$i]:\n$rows[$i]# instead of\n$rows[4]" if $rows[$i] ne $rows[4];
    if ($notes[$i] ne $notes[0])
    {
      print $notes[$i] eq '' ? "# not rewritten, $how[$i]\n" : "# DIFFERENT REWRITE, $how[$i]: $notes[$i]";
    }
    print "# DIFFERENT WARNINGS, $how[$i]:\n$others[$i]# instead of\n$others[4]" if $others[$i] ne $others[4];
  }
EOF
