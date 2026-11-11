# Trash provider and retention

The installed `Holonight::Trash` library provides policy parsing, Trash
discovery, metadata parsing, restore and permanent removal. It uses the mount
table and file-descriptor mount IDs. Offline automount paths are skipped.
Retention includes home and mounted local Trash, and includes NFS only when the
active mount point and export source match an opted-in pair.

The daily persistent systemd user timer runs a one-shot cleanup under the
user's account. The policy defaults to disabled with a suggested retention of
seven days. Retention accepts integers from 1 through 365.

```toml
enabled = false
retention_days = 7
nfs_shares = []
```

NFS opt-ins are `[[nfs_shares]]` tables with `mount_point` and `export_source`
strings. Cleanup reports unavailable opt-ins and failed or damaged entries to
the journal. It expires complete pairs by their recorded local `DeletionDate`.

Mutations lock `.holonight.lock` within the private Trash root and revalidate
the payload and sidecar. Directory deletion stays on the original mount and
does not follow links. Restore reserves the destination exclusively when it
needs to copy across filesystems or when no-overwrite rename is unavailable.
A failed copy preserves the Trash item and may leave a partial copy at the
destination. Metadata is unlinked after successful payload removal or rename.

The installed timer is pulled in on the next user-manager start. To activate
it in an existing session, run `systemctl --user daemon-reload` followed by
`systemctl --user start holonight-trash-cleanup.timer`.
