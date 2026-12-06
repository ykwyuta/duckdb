# Open-source web UI with live notebooks and an MCP endpoint (https://github.com/ykwyuta/duckdb-web), linked into the
# DuckDB binary. Build with:
#   make release EXTENSION_CONFIGS=.github/config/extensions/web.cmake
# To build from a local checkout instead, set DUCKDB_WEB_DIRECTORY=/path/to/duckdb-web.
duckdb_extension_load(web
    LOAD_TESTS
    GIT_URL https://github.com/ykwyuta/duckdb-web
    GIT_TAG d29fdefd2130301169ef05a999fa779a2ffe0cb7
    )
duckdb_extension_statically_link(web)

# the editor's SQL completion and formatting use the autocomplete extension
duckdb_extension_load(autocomplete)
duckdb_extension_statically_link(autocomplete)
