# Copyright (c) 2026-present, Marco Tusa. All rights reserved.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA
#
# Prints whether $pattern (a fixed string) appears in the error log of
# server 1 ($errlog, default mysqld.1.err): "found" or "not found".
--let COUNT_PATTERN = $pattern
--let COUNT_ERRLOG = $errlog
if ($errlog == '')
{
  --let COUNT_ERRLOG = $MYSQLTEST_VARDIR/log/mysqld.1.err
}
--perl
  my $file = $ENV{COUNT_ERRLOG};
  my $pattern = $ENV{COUNT_PATTERN};
  open(my $fh, '<', $file) or die "cannot open $file: $!";
  my $found = 0;
  while (my $line = <$fh>) {
    $found = 1 if index($line, $pattern) >= 0;
  }
  close($fh);
  print "# error log: '$pattern' ", ($found ? "found" : "not found"), "\n";
EOF
