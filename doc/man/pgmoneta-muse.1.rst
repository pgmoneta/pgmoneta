=============
pgmoneta-muse
=============

---------------------------------
Backup migrator for pgmoneta
---------------------------------

:Manual section: 1

SYNOPSIS
========

pgmoneta-muse {-s SERVER} {-b BACKUP_ID} [ -c CONFIG_FILE ]

DESCRIPTION
===========

pgmoneta-cli is a command line utility for pgmoneta.

OPTIONS
=======

-c, --config CONFIG_FILE
  Set the path to the pgmoneta_cli.conf file

-b, --backup-id BACKUP_ID
  Set the final backup in the backup chain, all backups in the chain will be migrated, or reused when they were migrated before

-d, --dry-run
  Check that the backup can be migrated, and which backups would be reused, without writing anything

-L, --logfile FILE
  Set the log file

-s, --server SERVER
  Set the target server name the backups correspond to post migration

-P, --password PASSWORD
  Set the password

-V, --version
  Display version information

-?, --help
  Display help

REPORTING BUGS
==============

pgmoneta is maintained on GitHub at https://github.com/pgmoneta/pgmoneta

COPYRIGHT
=========

pgmoneta is licensed under the 3-clause BSD License.

SEE ALSO
========

pgmoneta.conf(5), pgmoneta(1), pgmoneta-admin(1)
