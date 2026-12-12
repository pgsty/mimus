# covers: SPEC-020/AC-4, SPEC-020/AC-5, SPEC-020/AC-11, SPEC-023/AC-3
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('marked');
$node->init;
my $dir = $node->data_dir;
my $other = PostgreSQL::Test::Cluster->new('ordinary');
$other->init;
$node->command_checks_all(['pg_controldata', $dir], 0,
	[qr/Database system identifier/], [qr/^$/], 'ordinary control file');
$node->append_conf('postgresql.auto.conf',
	"  MIMUS_REQUIRED_FEATURES  = 'mysql, tde'   # preserved marker");
$node->command_checks_all(['pg_controldata', $dir], 0,
	[qr/Database system identifier/], [qr/TDE/], 'marked control file and warning');
my ($bindir) = run_command(['pg_config', '--bindir']);
my $before = slurp_file("$dir/global/pg_control");
for my $args (
	['pg_checksums', '--disable', '-D', $dir],
	['pg_checksums', '--enable', '-D', $dir],
	['pg_resetwal', '-D', $dir],
	['pg_rewind', '--target-pgdata', $dir, '--source-pgdata', $other->data_dir],
	['pg_upgrade', '-b', $bindir, '-B', $bindir, '--check', '-d', $dir, '-D', $other->data_dir],
	['pg_upgrade', '-b', $bindir, '-B', $bindir, '-d', $other->data_dir, '-D', $dir])
{
	command_fails_like($args, qr/TDE/, "$args->[0] stops before a protected write");
}
is(slurp_file("$dir/global/pg_control"), $before, 'protected control file intact');
done_testing();
