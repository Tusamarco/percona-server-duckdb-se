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

# DuckDB secondary engine. Built only with -DWITH_DUCKDB=ON.
OPTION(WITH_DUCKDB "Build the DuckDB secondary engine" OFF)

IF(NOT WITH_DUCKDB)
  MESSAGE(STATUS "Not building the DuckDB secondary engine "
                 "(use -DWITH_DUCKDB=ON to build it)")
  RETURN()
ENDIF()

MESSAGE(STATUS "Building the DuckDB secondary engine")
INCLUDE(${CMAKE_SOURCE_DIR}/cmake/duckdb.cmake)

# The plugin: ha_duckdb.so, loaded with plugin-load-add. VISIBILITY_HIDDEN hides
# our own symbols; --exclude-libs hides the symbols of the static DuckDB
# libraries, so they cannot clash with libraries the server also contains.
MYSQL_ADD_PLUGIN(duckdb
  ha_duckdb.cc
  duckdb_applier.cc
  duckdb_binlog_reader.cc
  duckdb_binlog_disk.cc
  duckdb_changes.cc
  duckdb_backup.cc
  duckdb_check.cc
  duckdb_maintenance.cc
  duckdb_history_view.cc
  duckdb_udf.cc
  duckdb_collation.cc
  duckdb_cpus.cc
  duckdb_ddl.cc
  duckdb_executor.cc
  duckdb_files.cc
  duckdb_history_import.cc
  duckdb_live_import.cc
  duckdb_guard.cc
  duckdb_history_requests.cc
  duckdb_i_s.cc
  duckdb_json.cc
  duckdb_lake.cc
  duckdb_load.cc
  duckdb_mysql_functions.cc
  duckdb_offload.cc
  duckdb_offload_blocks.cc
  duckdb_offload_functions.cc
  duckdb_offload_literals.cc
  duckdb_offload_strings.cc
  duckdb_progress.cc
  duckdb_lanes.cc
  duckdb_registry.cc
  duckdb_row_decoder.cc
  duckdb_session.cc
  duckdb_types.cc
  STORAGE_ENGINE
  MODULE_ONLY
  VISIBILITY_HIDDEN
  # library_mysys: my_num_vcpus() (DWL#12 step 7); mysqld does not export
  # it, so we link our own copy, as the thread_pool plugin does.
  LINK_LIBRARIES ext::duckdb extra::rapidjson ext::zlib extra::unordered_dense
                 library_mysys
)
# The plugin uses server-internal headers (binlog reader, replication, GTID
# state), which declare their server-only parts under MYSQL_SERVER, as the
# MOCK engine does.
TARGET_COMPILE_DEFINITIONS(duckdb PRIVATE MYSQL_SERVER)

# The git commit the plugin is built from (duckdb_plugin_version.h), checked
# at every build: shown in INFORMATION_SCHEMA.PLUGINS, the duckdb_version
# status variable and the error log. The header changes only with the
# commit, so an unchanged tree recompiles nothing.
SET(DUCKDB_VERSION_HEADER ${CMAKE_CURRENT_BINARY_DIR}/duckdb_plugin_version.h)
ADD_CUSTOM_TARGET(duckdb_plugin_version ALL
  COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
          -DOUTPUT=${DUCKDB_VERSION_HEADER}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/duckdb_version.cmake
  BYPRODUCTS ${DUCKDB_VERSION_HEADER}
  COMMENT "DuckDB plugin: git commit"
  VERBATIM)
ADD_DEPENDENCIES(duckdb duckdb_plugin_version)
TARGET_INCLUDE_DIRECTORIES(duckdb PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
IF(LINUX)
  # We hide only the symbols of the DuckDB libraries. The server's service
  # library (libmysqlservices.a) must stay visible: mysqld binds the plugin
  # service pointers with dlsym() when it loads the plugin.
  SET(_duckdb_hidden_libs)
  FOREACH(lib ${DUCKDB_STATIC_LIBS})
    LIST(APPEND _duckdb_hidden_libs lib${lib}.a)
  ENDFOREACH()
  STRING(REPLACE ";" ":" _duckdb_hidden_libs "${_duckdb_hidden_libs}")
  TARGET_LINK_OPTIONS(duckdb PRIVATE
    "LINKER:--exclude-libs,${_duckdb_hidden_libs}")
ENDIF()

# Unit tests of the row decoder and of the collapse rules (DWL#4 step 4b).
# They link with mysys and strings only (gunit_small), not with the server.
IF(WITH_UNIT_TESTS)
  MYSQL_ADD_EXECUTABLE(duckdb_apply-t
    tests/duckdb_apply-t.cc
    duckdb_row_decoder.cc
    duckdb_collation.cc
    duckdb_changes.cc
    duckdb_ddl.cc
    duckdb_cpus.cc
    ADD_TEST duckdb_apply
    LINK_LIBRARIES gunit_small
  )
  TARGET_INCLUDE_DIRECTORIES(duckdb_apply-t SYSTEM PRIVATE ${GMOCK_INCLUDE_DIRS})
ENDIF()

# We keep the build smoke test: it checks the DuckDB libraries alone.
MYSQL_ADD_EXECUTABLE(duckdb_build_smoke
  tests/duckdb_build_smoke.cc
  ADD_TEST duckdb_build_smoke
  LINK_LIBRARIES ext::duckdb
)
