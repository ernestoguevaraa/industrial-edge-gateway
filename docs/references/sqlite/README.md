# SQLite references

**Implementation:** MVP 3 SQLite message store with write-ahead logging (WAL), batching, atomic enqueue/acknowledge and configurable synchronous mode.

## Primary sources

- [SQLite documentation](https://www.sqlite.org/docs.html)
- [Write-Ahead Logging](https://www.sqlite.org/wal.html)
- [PRAGMA synchronous](https://www.sqlite.org/pragma.html#pragma_synchronous)
- [Atomic commit](https://www.sqlite.org/atomiccommit.html)
- [SQLite file format](https://www.sqlite.org/fileformat.html)

## Project-specific notes

The gateway uses a bounded **logical** count of messages and topic/payload bytes, not a hard limit on physical `.db` and `-wal` disk usage. WAL and database files may require additional free space; a full disk can prevent acknowledge/delete transactions as well as writes. `sync=normal` changes power-loss durability guarantees relative to `sync=full`.

See [MVP 3 performance](../../MVP3_PERFORMANCE.md), [design](../../MVP3_STORE_AND_FORWARD_DESIGN.md) and [runbook](../../RUNBOOK.md).
