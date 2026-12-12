# Copyright (c) 2022-2026, PostgreSQL Global Development Group
# Portions Copyright (c) 2026, PGSTY PTE. LTD.
# Maintained by Ruohang Feng @ PGSTY (rh@vonng.com)

pg_checksums_sources = files(
  'pg_checksums.c',
)

if host_system == 'windows'
  pg_checksums_sources += rc_bin_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'pg_checksums',
    '--FILEDESC', 'pg_checksums - verify data checksums in an offline cluster',])
endif

pg_checksums = executable('pg_checksums',
  pg_checksums_sources,
  include_directories: [timezone_inc],
  dependencies: [frontend_code, libpq],
  kwargs: default_bin_args,
)
bin_targets += pg_checksums

tests += {
  'name': 'pg_checksums',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'tap': {
    'tests': [
      't/001_basic.pl',
      't/002_actions.pl',
      't/003_mimus.pl',
    ],
  },
}

subdir('po', if_found: libintl)
