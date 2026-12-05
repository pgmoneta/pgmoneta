# pgmoneta-walfilter

`pgmoneta-walfilter` is a command-line utility that filters PostgreSQL Write-Ahead Log (WAL) files based on user-defined rules.

## Overview

The tool reads WAL files from a source directory, applies filtering rules to remove unwanted operations or transactions, recalculates the CRC checksums, and writes the filtered WAL files to a target directory.

## Filtering Rules

The tool supports two types of filtering:

1. **Transaction ID (XID) filtering**: Filter out specific transaction IDs
   - Specify a list of XIDs to remove from the WAL stream
   - All records associated with these XIDs will be filtered out

2. **Operation-based filtering**: Filter out specific database operations
   - `DELETE`: Removes all DELETE operations and their associated transactions from the WAL stream

## Configuration

The tool uses two configuration files:
1. A YAML configuration file (required) that specifies source/target directories, filtering rules, and other settings
2. A `pgmoneta_walfilter.conf` file (optional) for logging configuration

### YAML Configuration

The YAML file is the main configuration file that specifies what to filter and where to write the output.

Example with filtering rules:

```yaml
source_dir: /path/to/source/backup/directory
target_dir: /path/to/target/directory
configuration_file: /etc/pgmoneta/pgmoneta_walfilter.conf
rules:                             # Optional: filtering rules
  - xids:                          # Filter by transaction IDs
    - 752
    - 753
```

### pgmoneta_walfilter.conf

The `pgmoneta_walfilter.conf` file is used for logging configuration and is loaded from either the path specified in the YAML configuration, or `/etc/pgmoneta/pgmoneta_walfilter.conf` if not provided.

## [pgmoneta_walfilter]

| Property | Default | Unit | Required | Description |
| :------- | :------ | :--- | :------- | :---------- |
| log_type | console | String | No | The logging type (console, file, syslog) |
| log_level | info | String | No | The logging level, any of the (case insensitive) strings `FATAL`, `ERROR`, `WARN`, `INFO` and `DEBUG` (that can be more specific as `DEBUG1` thru `DEBUG5`). Debug level greater than 5 will be set to `DEBUG5`. Not recognized values will make the log_level be `INFO` |
| log_path | pgmoneta.log | String | No | The log file location. Can be a strftime(3) compatible string. |
| encryption | none | String | No | The encryption mode for encrypt wal and data<br/> `none`: No encryption <br/> `aes \| aes-256 \| aes-256-gcm`: AES GCM (Galois/Counter Mode) mode with 256 bit key length (Recommended)<br/> `aes-192 \| aes-192-gcm`: AES GCM mode with 192 bit key length<br/> `aes-128 \| aes-128-gcm`: AES GCM mode with 128 bit key length |

## Server section

| Property | Default | Unit | Required | Description |
| :------- | :------ | :--- | :------- | :---------- |
| host | | String | Yes | The address of the PostgreSQL instance |
| port | | Int | Yes | The port of the PostgreSQL instance |
| user | | String | Yes | The replication user name |

## Demo: Filtering by Transaction IDs (XIDs)

This demo shows how to filter specific transactions from WAL files using `pgmoneta-walfilter`.

### Step 1: Create a YAML configuration file

Create a file named `~/filter_config.yaml` with the following content:

```yaml
source_dir: ~/demo/source
target_dir: ~/demo/target
configuration_file: ~/pgmoneta_walfilter.conf
rules:
  - xids:
    - 40976
```

### Step 2: (Optional) Create a pgmoneta_walfilter.conf file

If you want custom logging configuration, create a `pgmoneta_walfilter.conf` file:

```ini
[pgmoneta-walfilter]
log_type = file
log_level = debug5
log_path = /tmp/pgmoneta.log
```

### Step 3: Prepare the source WAL files

Ensure you have WAL files in your source directory:

```bash
➜  ~ ls ~/demo/source
000000010000000000000015
```

### Step 4: Inspect the original WAL file

Use `pgmoneta-walinfo` to inspect the original WAL file and identify XIDs to filter:

```bash
➜  ~ pgmoneta-walinfo ~/demo/source/000000010000000000000015
Standby     | 0/14000100 | 0/15000028 | 42   | 42     | 40969 | 2026-12-02 20:37:39.922048 UTC | LOCK xid 40969 db 16384 rel 16535
Storage     | 0/15000028 | 0/15000058 | 42   | 42     | 40969 | 2026-12-02 20:37:39.922048 UTC | CREATE base/16384/16535
Heap        | 0/15000058 | 0/15000088 | 54   | 5154   | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT off: 27, flags: 0x00 blkref #0: rel 1663/16384/1247 fork main blk 15 (FPW); hole: offset: 132, length: 3092
Btree       | 0/15000088 | 0/150014B0 | 53   | 6213   | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT_LEAF off: 306 blkref #0: rel 1663/16384/2703 fork main blk 2 (FPW); hole: offset: 1248, length: 2032
Btree       | 0/150014B0 | 0/15002D10 | 53   | 7441   | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT_LEAF off: 149 blkref #0: rel 1663/16384/2704 fork main blk 4 (FPW); hole: offset: 924, length: 804
Heap2       | 0/15002D10 | 0/15004A40 | 57   | 7253   | 40969 | 2026-12-02 20:37:39.922048 UTC | MULTI_INSERT ntuples: 1, flags: 0x02 blkref #0: rel 1663/16384/2608 fork main blk 13 (FPW); hole: offset: 588, length: 996
Btree       | 0/15004A40 | 0/150066B0 | 53   | 4305   | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT_LEAF off: 66 blkref #0: rel 1663/16384/2673 fork main blk 10 (FPW); hole: offset: 620, length: 3940
Btree       | 0/150066B0 | 0/15007788 | 53   | 7845   | 40969 | 2026-12-02 20:37:39.922048 UTC | DEDUP nintervals: 10 blkref #0: rel 1663/16384/2674 fork main blk 7 (FPW); hole: offset: 840, length: 400
Btree       | 0/15007788 | 0/15009648 | 72   | 72     | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT_LEAF off: 176 blkref #0: rel 1663/16384/2674 fork main blk 7
Heap        | 0/15009648 | 0/15009690 | 211  | 211    | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT off: 28, flags: 0x00 blkref #0: rel 1663/16384/1247 fork main blk 15
Btree       | 0/15009690 | 0/15009768 | 64   | 64     | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT_LEAF off: 306 blkref #0: rel 1663/16384/2703 fork main blk 2
...
Heap2       | 0/1568D588 | 0/1568D5D8 | 85   | 85     | 40975 | 2026-12-02 20:37:40.157876 UTC | MULTI_INSERT ntuples: 1, flags: 0x02, offsets: [155] blkref #0: rel 1663/16384/2608 fork main blk 13
Btree       | 0/1568D5D8 | 0/1568D630 | 72   | 72     | 40975 | 2026-12-02 20:37:40.157876 UTC | INSERT_LEAF off: 29 blkref #0: rel 1663/16384/2673 fork main blk 11
Btree       | 0/1568D630 | 0/1568D678 | 72   | 72     | 40975 | 2026-12-02 20:37:40.157876 UTC | INSERT_LEAF off: 183 blkref #0: rel 1663/16384/2674 fork main blk 7
Transaction | 0/1568D678 | 0/1568D6C0 | 1093 | 1093   | 40975 | 2026-12-02 20:37:40.157876 UTC | COMMIT 2026-12-02 20:37:40.157876 UTC; inval msgs: catcache 82 catcache 81 catcache 82 catcache 81 catcache 57 catcache 56 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 57 catcache 56 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 57 catcache 56 catcache 7 catcache 6 catcache 7 catcache 6 catcache 34 catcache 57 catcache 56 catcache 57 catcache 56 catcache 57 catcache 56 snapshot 2608 relcache 16543 relcache 16546 relcache 16547 relcache 16546 snapshot 2608 relcache 16546 relcache 16547 relcache 16543 snapshot 2608
Heap2       | 0/1568D6C0 | 0/1568DB08 | 3666 | 3666   | 40976 | 2026-12-02 20:37:40.188858 UTC | MULTI_INSERT+INIT ntuples: 226, flags: 0x00 blkref #0: rel 1663/16384/16543 fork main blk 0
Heap2       | 0/1568DB08 | 0/1568E978 | 3666 | 3666   | 40976 | 2026-12-02 20:37:40.188858 UTC | MULTI_INSERT+INIT ntuples: 226, flags: 0x00 blkref #0: rel 1663/16384/16543 fork main blk 1
Heap2       | 0/1568E978 | 0/1568F7D0 | 3666 | 3666   | 40976 | 2026-12-02 20:37:40.188858 UTC | MULTI_INSERT+INIT ntuples: 226, flags: 0x00 blkref #0: rel 1663/16384/16543 fork main blk 2
Heap2       | 0/1568F7D0 | 0/15690640 | 3666 | 3666   | 40976 | 2026-12-02 20:37:40.188858 UTC | MULTI_INSERT+INIT ntuples: 226, flags: 0x00 blkref #0: rel 1663/16384/16543 fork main blk 3
Heap2       | 0/15690640 | 0/15691498 | 1586 | 1586   | 40976 | 2026-12-02 20:37:40.188858 UTC | MULTI_INSERT+INIT ntuples: 96, flags: 0x02 blkref #0: rel 1663/16384/16543 fork main blk 4
...
Heap2       | 0/15759F20 | 0/1575A260 | 3666 | 3666   | 40976 | 2026-12-02 20:37:40.188858 UTC | MULTI_INSERT+INIT ntuples: 226, flags: 0x00 blkref #0: rel 1663/16384/16543 fork main blk 217
Heap2       | 0/1575A260 | 0/1575B0B8 | 3666 | 3666   | 40976 | 2026-12-02 20:37:40.188858 UTC | MULTI_INSERT+INIT ntuples: 226, flags: 0x00 blkref #0: rel 1663/16384/16543 fork main blk 218
Heap2       | 0/1575B0B8 | 0/1575BF10 | 3666 | 3666   | 40976 | 2026-12-02 20:37:40.188858 UTC | MULTI_INSERT+INIT ntuples: 226, flags: 0x00 blkref #0: rel 1663/16384/16543 fork main blk 219
Heap2       | 0/1575BF10 | 0/1575CD80 | 3666 | 3666   | 40976 | 2026-12-02 20:37:40.188858 UTC | MULTI_INSERT+INIT ntuples: 226, flags: 0x00 blkref #0: rel 1663/16384/16543 fork main blk 220
Heap2       | 0/1575CD80 | 0/1575DBD8 | 914  | 914    | 40976 | 2026-12-02 20:37:40.188858 UTC | MULTI_INSERT+INIT ntuples: 54, flags: 0x02 blkref #0: rel 1663/16384/16543 fork main blk 221
Transaction | 0/1575DBD8 | 0/1575DF70 | 34   | 34     | 40976 | 2026-12-02 20:37:40.188858 UTC | COMMIT 2026-12-02 20:37:40.188858 UTC
Storage     | 0/1575DF70 | 0/1575DF98 | 42   | 42     | 0     |                                | CREATE base/16384/16548
Standby     | 0/1575DF98 | 0/1575DFC8 | 42   | 42     | 40977 | 2026-12-02 20:37:40.209904 UTC | LOCK xid 40977 db 16384 rel 16548
Heap        | 0/1575DFC8 | 0/1575DFF8 | 207  | 207    | 40977 | 2026-12-02 20:37:40.209904 UTC | INSERT off: 21, flags: 0x00 blkref #0: rel 1663/16384/16522 fork main blk 12
Btree       | 0/1575DFF8 | 0/1575E0E0 | 64   | 64     | 40977 | 2026-12-02 20:37:40.209904 UTC | INSERT_LEAF off: 117 blkref #0: rel 1663/16384/16525 fork main blk 2
Btree       | 0/1575E0E0 | 0/1575E120 | 72   | 72     | 40977 | 2026-12-02 20:37:40.209904 UTC | INSERT_LEAF off: 17 blkref #0: rel 1663/16384/16526 fork main blk 1
Btree       | 0/1575E120 | 0/1575E168 | 64   | 64     | 40977 | 2026-12-02 20:37:40.209904 UTC | INSERT_LEAF off: 274 blkref #0: rel 1663/16384/16527 fork main blk 1
Heap2       | 0/1575E168 | 0/1575E1A8 | 168  | 168    | 40977 | 2026-12-02 20:37:40.209904 UTC | MULTI_INSERT ntuples: 1, flags: 0x02, offsets: [82] blkref #0: rel 1663/16384/1249 fork main blk 71
Btree       | 0/1575E1A8 | 0/1575E250 | 64   | 64     | 40977 | 2026-12-02 20:37:40.209904 UTC | INSERT_LEAF off: 53 blkref #0: rel 1663/16384/2658 fork main blk 17
...
```

### Step 5: Run pgmoneta-walfilter

Execute the filtering command:

```bash
pgmoneta-walfilter ~/filter_config.yaml
```

### Step 6: Verify the filtered WAL file

Inspect the filtered WAL file to confirm the specified XIDs have been removed:

```bash
➜  ~ pgmoneta-walinfo ~/demo/target/000000010000000000000015
Standby     | 0/14000100 | 0/15000028 | 42   | 42     | 40969 | 2026-12-02 20:37:39.922048 UTC | LOCK xid 40969 db 16384 rel 16535
Storage     | 0/15000028 | 0/15000058 | 42   | 42     | 40969 | 2026-12-02 20:37:39.922048 UTC | CREATE base/16384/16535
Heap        | 0/15000058 | 0/15000088 | 54   | 5154   | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT off: 27, flags: 0x00 blkref #0: rel 1663/16384/1247 fork main blk 15 (FPW); hole: offset: 132, length: 3092
Btree       | 0/15000088 | 0/150014B0 | 53   | 6213   | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT_LEAF off: 306 blkref #0: rel 1663/16384/2703 fork main blk 2 (FPW); hole: offset: 1248, length: 2032
Btree       | 0/150014B0 | 0/15002D10 | 53   | 7441   | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT_LEAF off: 149 blkref #0: rel 1663/16384/2704 fork main blk 4 (FPW); hole: offset: 924, length: 804
Heap2       | 0/15002D10 | 0/15004A40 | 57   | 7253   | 40969 | 2026-12-02 20:37:39.922048 UTC | MULTI_INSERT ntuples: 1, flags: 0x02 blkref #0: rel 1663/16384/2608 fork main blk 13 (FPW); hole: offset: 588, length: 996
Btree       | 0/15004A40 | 0/150066B0 | 53   | 4305   | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT_LEAF off: 66 blkref #0: rel 1663/16384/2673 fork main blk 10 (FPW); hole: offset: 620, length: 3940
Btree       | 0/150066B0 | 0/15007788 | 53   | 7845   | 40969 | 2026-12-02 20:37:39.922048 UTC | DEDUP nintervals: 10 blkref #0: rel 1663/16384/2674 fork main blk 7 (FPW); hole: offset: 840, length: 400
Btree       | 0/15007788 | 0/15009648 | 72   | 72     | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT_LEAF off: 176 blkref #0: rel 1663/16384/2674 fork main blk 7
Heap        | 0/15009648 | 0/15009690 | 211  | 211    | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT off: 28, flags: 0x00 blkref #0: rel 1663/16384/1247 fork main blk 15
Btree       | 0/15009690 | 0/15009768 | 64   | 64     | 40969 | 2026-12-02 20:37:39.922048 UTC | INSERT_LEAF off: 306 blkref #0: rel 1663/16384/2703 fork main blk 2
...
Heap2       | 0/1568D588 | 0/1568D5D8 | 85   | 85     | 40975 | 2026-12-02 20:37:40.157876 UTC | MULTI_INSERT ntuples: 1, flags: 0x02, offsets: [155] blkref #0: rel 1663/16384/2608 fork main blk 13
Btree       | 0/1568D5D8 | 0/1568D630 | 72   | 72     | 40975 | 2026-12-02 20:37:40.157876 UTC | INSERT_LEAF off: 29 blkref #0: rel 1663/16384/2673 fork main blk 11
Btree       | 0/1568D630 | 0/1568D678 | 72   | 72     | 40975 | 2026-12-02 20:37:40.157876 UTC | INSERT_LEAF off: 183 blkref #0: rel 1663/16384/2674 fork main blk 7
Transaction | 0/1568D678 | 0/1568D6C0 | 1093 | 1093   | 40975 | 2026-12-02 20:37:40.157876 UTC | COMMIT 2026-12-02 20:37:40.157876 UTC; inval msgs: catcache 82 catcache 81 catcache 82 catcache 81 catcache 57 catcache 56 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 57 catcache 56 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 7 catcache 6 catcache 57 catcache 56 catcache 7 catcache 6 catcache 7 catcache 6 catcache 34 catcache 57 catcache 56 catcache 57 catcache 56 catcache 57 catcache 56 snapshot 2608 relcache 16543 relcache 16546 relcache 16547 relcache 16546 snapshot 2608 relcache 16546 relcache 16547 relcache 16543 snapshot 2608
Storage     | 0/1575DF70 | 0/1575DF98 | 42   | 42     | 0     |                                | CREATE base/16384/16548
Standby     | 0/1575DF98 | 0/1575DFC8 | 42   | 42     | 40977 | 2026-12-02 20:37:40.209904 UTC | LOCK xid 40977 db 16384 rel 16548
Heap        | 0/1575DFC8 | 0/1575DFF8 | 207  | 207    | 40977 | 2026-12-02 20:37:40.209904 UTC | INSERT off: 21, flags: 0x00 blkref #0: rel 1663/16384/16522 fork main blk 12
Btree       | 0/1575DFF8 | 0/1575E0E0 | 64   | 64     | 40977 | 2026-12-02 20:37:40.209904 UTC | INSERT_LEAF off: 117 blkref #0: rel 1663/16384/16525 fork main blk 2
Btree       | 0/1575E0E0 | 0/1575E120 | 72   | 72     | 40977 | 2026-12-02 20:37:40.209904 UTC | INSERT_LEAF off: 17 blkref #0: rel 1663/16384/16526 fork main blk 1
Btree       | 0/1575E120 | 0/1575E168 | 64   | 64     | 40977 | 2026-12-02 20:37:40.209904 UTC | INSERT_LEAF off: 274 blkref #0: rel 1663/16384/16527 fork main blk 1
Heap2       | 0/1575E168 | 0/1575E1A8 | 168  | 168    | 40977 | 2026-12-02 20:37:40.209904 UTC | MULTI_INSERT ntuples: 1, flags: 0x02, offsets: [82] blkref #0: rel 1663/16384/1249 fork main blk 71
Btree       | 0/1575E1A8 | 0/1575E250 | 64   | 64     | 40977 | 2026-12-02 20:37:40.209904 UTC | INSERT_LEAF off: 53 blkref #0: rel 1663/16384/2658 fork main blk 17
...
```

### Expected Results

- The filtered WAL file should have all records with the specified XIDs marked as NOOP
- `pgmoneta-walinfo` does not list NOOP records, so the filtered transaction no longer appears in its output
- The CRC checksums are automatically recalculated for the modified WAL files
- The filtered WAL files are written to the target directory specified in the YAML configuration
