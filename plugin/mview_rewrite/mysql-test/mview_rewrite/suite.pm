package My::Suite::Mview_rewrite;

@ISA = qw(My::Suite);

return "No mview_rewrite plugin" unless $ENV{MVIEW_REWRITE_SO};
return "Not run for embedded server" if $::opt_embedded_server;

sub is_default { 1 }

bless { };
