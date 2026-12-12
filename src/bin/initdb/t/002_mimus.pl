# covers: SPEC-019/AC-9, SPEC-019/AC-10, SPEC-019/AC-11
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('mimus');
$node->init;
$node->start;
my $path = $node->data_dir . '/postgresql.auto.conf';
unlike(slurp_file($path), qr/^mimus_required_features/m, 'ordinary cluster is unmarked');
# covers: SPEC-025/AC-2
$node->append_conf('postgresql.auto.conf', "mimus_required_features = 'future_feature'");
$node->safe_psql('postgres', "ALTER SYSTEM SET work_mem = '7MB'");
$node->safe_psql('postgres', 'ALTER SYSTEM RESET work_mem');
like(slurp_file($path), qr/^mimus_required_features = 'future_feature'$/m,
	'named ALTER SYSTEM copies unrelated declarations without interpreting them');
isnt($node->psql('postgres', 'ALTER SYSTEM RESET mimus_required_features'), 0,
	'the marker itself cannot be reset through ALTER SYSTEM');
isnt($node->psql('postgres', 'ALTER SYSTEM RESET ALL'), 0,
	'RESET ALL refuses to discard an unknown requirement');
open(my $plain, '>', $path) or die "open $path: $!";
close($plain) or die "close $path: $!";

$node->append_conf('postgresql.auto.conf', "work_mem = '8MB");
$node->safe_psql('postgres', 'ALTER SYSTEM RESET ALL');
unlike(slurp_file($path), qr/work_mem/, 'ordinary RESET ALL repairs invalid configuration');

$node->append_conf('postgresql.auto.conf', "work_mem = '8MB");
$node->append_conf('postgresql.auto.conf', "MIMUS_REQUIRED_FEATURES = 'tde'");
my $before = slurp_file($path);
isnt($node->psql('postgres', 'ALTER SYSTEM RESET ALL'), 0,
	'refuse to discard a possible requirement in invalid configuration');
is(slurp_file($path), $before, 'failed reset leaves the file intact');

open(my $conf, '>', $path) or die "open $path: $!";
print $conf "include 'mimus-reset-test.conf'\n";
close($conf) or die "close $path: $!";
$node->append_conf('mimus-reset-test.conf', "mimus_required_features = 'mysql'");
$node->safe_psql('postgres', 'ALTER SYSTEM RESET ALL');
is($node->safe_psql('postgres', 'SHOW mimus_required_features'), 'mysql',
	'RESET ALL preserves an included requirement');
$node->stop;
$node->append_conf('postgresql.auto.conf', "mimus_required_features = 'babelfish'");
command_fails_like([ 'postgres', '--single', '-D', $node->data_dir,
	'-c', 'mimus_required_features=', 'postgres' ],
	qr/requires.*babelfish/, 'single user detects missing capability despite override');
ok(!$node->start(fail_ok => 1), 'postmaster refuses missing feature');
like(slurp_file($node->logfile), qr/requires.*babelfish/, 'postmaster names missing feature');
done_testing();
