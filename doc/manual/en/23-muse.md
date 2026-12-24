\newpage

# pgmoneta-muse (beta)

pgmoneta-muse is pgmoneta's backup migrator. It currently supports migrating backups and WAL segments from pgbackrest.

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
- pgmoneta-muse checks each file it migrates against the SHA1 checksum in the pgBackRest backup manifest, and each WAL segment against the SHA1 checksum in its name in the archive. If one doesn't match, the migration fails and the log names it. `pgbackrest verify` lists every damaged file at once.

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