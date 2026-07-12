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

## Usage
Before you run, chown your archive directory to `pgmoneta` user. Below is an example command to migrate a chain of backups that ends at `20260621-223831F_20260621-224309I` to server `primary`.
```
pgmoneta-muse -s primary -b 20260621-223831F_20260621-224309I -c ~/workspace/pgmoneta.conf
```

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