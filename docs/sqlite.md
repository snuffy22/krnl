## Testing SQLite on ext2

Supply a directory containing the SQLite amalgamation (`sqlite3.c` and
`sqlite3.h`). For a small interactive x86-64 test image, run

```sh
make ARCH=x86_64 SQLITE_DIR=/path/to/sqlite-amalgamation \
    EXT2_TOOLS="sqlitetest vmmtest" run-sh
```

Run `/ext2/bin/sqlitetest` in the guest. It uses the stock Unix VFS and a
temporary database under `/ext2/tmp`. A writer exits with an open transaction.
A reader checks recovery and holds a snapshot across a second writer's commit.
The test checks passive and truncate checkpoints, deletes an indexed row,
then reopens the database with mmap enabled and checks integrity. This tests
process exit, not loss of power.

The test build sets SQLite's mmap limit to 1 MiB because SQLite defaults
to zero on unrecognized targets. To compile both C files with rivr, add
`SQLITE_CC='/path/to/rivr --target x86-64-krnl'` with the C argument
conversion fix from rivr commit `dc213888`. Remove
`build/x86_64/user/ext2_sqlitetest.elf` when switching compilers.
