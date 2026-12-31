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
does not follow links. Restore uses a no-overwrite rename on the same mount.
Across mounts it copies into a private directory beside the destination, syncs the
copy and publishes it with `RENAME_NOREPLACE`. If copying or publication fails,
including when the filesystem lacks atomic no-overwrite rename, restore cleans
up staging and preserves the Trash item. After publication it syncs the parent
before removing the original payload and then its metadata. A post-publication
failure reports which cleanup step failed and may leave both copies.

The installed timer is pulled in on the next user-manager start. To activate
it in an existing session, run `systemctl --user daemon-reload` followed by
`systemctl --user start holonight-trash-cleanup.timer`.
