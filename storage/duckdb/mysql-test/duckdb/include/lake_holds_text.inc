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
# Prints which of the subject's values are in the lake file $LAKE_FILE or
# its WAL (the erasure test, DWL#17 17c). $ERASE_LABEL names the server.
--perl
my $data = '';
for my $f ($ENV{LAKE_FILE}, "$ENV{LAKE_FILE}.wal") {
  next unless -e $f;
  open(my $fh, '<:raw', $f) or die "cannot open $f: $!";
  local $/;
  $data .= <$fh>;
  close $fh;
}
for my $v ('subject-4711-first-order', 'subject-4711-second-order',
           'subject-4711-live-order', 'subject-4711-corrected') {
  print "$ENV{ERASE_LABEL} lake file, $v: ",
        index($data, $v) >= 0 ? "present\n" : "absent\n";
}
EOF
