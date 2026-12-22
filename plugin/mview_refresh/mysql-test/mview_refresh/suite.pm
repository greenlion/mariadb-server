package My::Suite::Mview_refresh;

@ISA = qw(My::Suite);

return "No mview_refresh plugin" unless $ENV{MVIEW_REFRESH_SO};
return "Not run for embedded server" if $::opt_embedded_server;

sub is_default { 1 }

bless { };
