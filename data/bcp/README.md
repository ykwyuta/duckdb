# SQL Server bcp test files

Most files in this directory were exported with the `bcp` utility from SQL Server 2022 (the
`mcr.microsoft.com/mssql/server:2022-latest` container image), using the tables that `setup.sql` creates
in a database with the `Japanese_CI_AS` collation. Unicode native files are named `.un` rather than `.N`, so that
they do not collide with the `.n` files on case-insensitive file systems:

```sh
for t in all_types not_null jp orders sales; do
  bcp $t out $t.n.dat -n ...      # native format
  bcp $t out $t.un.dat -N ...     # unicode native format
  bcp $t format nul -n -f $t.n.fmt ...
  bcp $t format nul -N -f $t.un.fmt ...
done
for t in all_types jp; do
  bcp $t out $t.c.dat -c ...      # character format
  bcp $t out $t.w.dat -w ...      # unicode character format
  bcp $t format nul -c -f $t.c.fmt ...
  bcp $t format nul -w -f $t.w.fmt ...
done
```

The other files are written by hand:

- `orders.n.xml`: an XML format file for `orders.n.dat`
- `jp.skip.fmt`: a format file for `jp.n.dat` that skips and reorders columns
- `truncated.dat`: `not_null.n.dat` with the last 5 bytes cut off
- `latin1.dat` and `chunked.dat`: written by `generate_bcp_files.py`
