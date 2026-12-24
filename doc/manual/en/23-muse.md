\newpage

# pgmoneta-muse (beta)

pgmoneta-muse is pgmoneta's backup migrator. It currently supports migrating backups and WAL segments from pgbackrest and Barman.

## Migration from pgbackrest
pgmoneta-muse currently supports migrating file level incremental backups and full backups to pgmoneta. 

### Not supported
- Differential backups 
- Block level incremental backups 
- Bundled files
- Multipe backup chains
- zstd and lz4 compressed backups
- Tablespaces

### Limits
- PgBackRest manages backups at stanza level, while pgmoneta is at server level. As a result, backups under one stanza will be migrated under one designated server.
- pgmoneta does not support incremental backup branching, so only one backup and its direct ancestors will be migrated at a time. We currently do not support multiple chains in one directory. 
- pgmoneta-muse currently does not migrate the master key vault automatically. If you wish to encrypt the migrated backup, first configure the master key using `pgmoneta-admin master-key` command.
- pgmoneta-muse never changes the backups and WAL that are already in `base_dir`, and only WAL segments that are missing are added. A backup it migrated before from the same pgBackRest backup of the same database system, with the same `compression` and `encryption`, is reused, so an incremental can be migrated after its full and a migration can be run again. Any other backup with the same label makes the migration fail, which includes backups migrated by an older pgmoneta-muse, as they don't record their pgBackRest backup. If a migration fails, only what it wrote is removed. If it is killed, the next run migrates its incomplete backups again, or pgmoneta removes them at its next start. Only one pgmoneta-muse can migrate into a `base_dir` at a time, a second one is refused. Stop pgmoneta while pgmoneta-muse runs, since its retention could otherwise remove a backup that is still being written.

## Usage
Before you run, chown your archive directory to `pgmoneta` user. Below is an example command to migrate a chain of backups that ends at `20260621-223831F_20260621-224309I` to server `primary`.
```
pgmoneta-muse -s primary -b 20260621-223831F_20260621-224309I -c ~/workspace/pgmoneta.conf
```

Add `-d` (`--dry-run`) to check that the backup can be migrated, and which backups would be reused, without writing anything.

The configuration file `pgmoneta.conf` is your main configuration file and can be used by pgmoneta core. Configure the muse with a dedicated `muse` section. You do not need to configure the server part at migration time. An example is shown below.

```
[pgmoneta]
log_type = file
log_level = debug
log_mode = create
log_path = /tmp/pgmoneta_muse.log
base_dir = /home/haoranzhang/workspace/migrated_backup
compression = zstd
encryption = aes-256-gcm
encryption = none

[muse]
source_password=zWaf6XtpjIVZC5444yXB+cgFDFl7MxGlgkZSaoPvTGirhPygu4jOKOXf9LO4vjfO
source_tool = pgbackrest
source_data_dir = /home/haoranzhang/workspace/pgbackrest_repo
source_wal_dir = /home/haoranzhang/workspace/pgbackrest_repo/18-1
```

## Migration from Barman
pgmoneta-muse migrates Barman full backups and PostgreSQL 17 block level incremental backups to pgmoneta. An incremental backup is migrated together with all its parents, and becomes an incremental backup in pgmoneta.

### Supported
- `backup_method = postgres` in plain format, or in tar format with gzip, lz4 or zstd compression
- `backup_method = rsync`
- WAL that is uncompressed or compressed with gzip, bzip2, zstd or lz4

### Not supported
- Encrypted backups and WAL
- Tablespaces
- WAL compressed with xz, snappy or a custom compression
- Backups that are not in `DONE` status

### Usage
Point `source_data_dir` to the `base` directory of the Barman server and `source_wal_dir` to its `wals` directory, and use the Barman backup ID with `-b`. pgmoneta-muse reads the `backup.info` of a backup from `base/<backup_id>/` or from `meta/` next to `base`, where newer Barman versions keep it.

```
pgmoneta-muse -s primary -b 20260621T223831 -c ~/workspace/pgmoneta.conf
```

```
[pgmoneta]
log_type = file
log_level = info
log_path = /tmp/pgmoneta_muse.log
base_dir = /home/pgmoneta/backup
compression = zstd
encryption = none

[muse]
source_tool = barman
source_data_dir = /var/lib/barman/pg/base
source_wal_dir = /var/lib/barman/pg/wals
```
