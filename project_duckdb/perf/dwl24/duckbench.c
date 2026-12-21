// duckbench <db file> <sql file>: runs the statements of the file (one per
// line; lines starting with "--" are labels echoed as they are), in one
// connection, and prints for each the elapsed time and the result (first
// rows). For DWL#24 measurements; not part of the plugin.
#include <duckdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: duckbench <db> <sql file>\n");
    return 2;
  }
  duckdb_database db;
  duckdb_connection con;
  if (duckdb_open(argv[1], &db) != DuckDBSuccess) {
    fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }
  duckdb_connect(db, &con);
  FILE *f = fopen(argv[2], "r");
  if (f == NULL) return 1;
  static char line[1 << 20];
  while (fgets(line, sizeof line, f) != NULL) {
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (n == 0) continue;
    if (strncmp(line, "--", 2) == 0) {
      printf("%s\n", line);
      fflush(stdout);
      continue;
    }
    duckdb_result r;
    const double t0 = now_ms();
    const duckdb_state st = duckdb_query(con, line, &r);
    const double ms = now_ms() - t0;
    if (st != DuckDBSuccess) {
      printf("  ERROR %.1f ms: %s\n    %s\n", ms, duckdb_result_error(&r), line);
    } else {
      const idx_t rows = duckdb_row_count(&r);
      const idx_t cols = duckdb_column_count(&r);
      printf("  %10.1f ms  rows=%llu  ", ms, (unsigned long long)rows);
      const int full = strncmp(line, "EXPLAIN", 7) == 0;
      for (idx_t i = 0; full && i < rows; i++) {
        char *v = duckdb_value_varchar(&r, cols - 1, i);
        printf("\n%s", v ? v : "NULL");
        duckdb_free(v);
      }
      for (idx_t i = 0; !full && i < rows && i < 3; i++) {
        for (idx_t c = 0; c < cols && c < 4; c++) {
          char *v = duckdb_value_varchar(&r, c, i);
          printf("%s%s", c ? "," : "[", v ? v : "NULL");
          duckdb_free(v);
        }
        printf("] ");
      }
      printf("\n");
    }
    fflush(stdout);
    duckdb_destroy_result(&r);
  }
  fclose(f);
  duckdb_disconnect(&con);
  duckdb_close(&db);
  return 0;
}
