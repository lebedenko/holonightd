# Filtering and Viewing holonight-healthd Logs with journalctl

This document provides a reference guide for querying, filtering, and streaming `holonight-healthd` log output using Linux `journalctl`.

---

## 1. Systemd Service Logging

When `holonight-healthd` is running as a systemd service:

### View All Service Logs
```bash
journalctl -u holonight-healthd.service
```

### Follow Log Output (Live Tail)
Stream log entries in real-time as they are written:
```bash
journalctl -u holonight-healthd.service -f
```

### Limit Number of Entries
Display only the most recent $N$ entries (e.g., last 100 lines):
```bash
journalctl -u holonight-healthd.service -n 100
```

### User-Level Service Instance
If `holonight-healthd` is managed as a user service (`systemctl --user`):
```bash
journalctl --user -u holonight-healthd.service
```

---

## 2. Process & Binary Name Filtering

If `holonight-healthd` is executed outside of systemd service management (e.g., directly from the CLI or via custom runners):

### Filter by Process Name (`_COMM`)
Linux truncates this process name to 15 characters.
```bash
journalctl _COMM=holonight-healt
```

### Filter by Executable Path
```bash
journalctl /usr/bin/holonight-healthd
```

### Filter by Syslog Identifier
The logger uses the `holonightd` identifier. Combine it with the executable path to select the health daemon.
```bash
journalctl -t holonightd /usr/bin/holonight-healthd
```

---

## 3. Time Window Filtering

### Current Boot Logs
Show logs recorded since the latest system boot:
```bash
journalctl -u holonight-healthd.service -b
```

### Relative Time Ranges
Query logs within relative timeframes:
```bash
# Logs from the last hour
journalctl -u holonight-healthd.service --since "1 hour ago"

# Logs from today
journalctl -u holonight-healthd.service --since "today"
```

### Absolute Time Ranges
Filter between specific timestamps:
```bash
journalctl -u holonight-healthd.service --since "2026-07-31 00:00:00" --until "2026-07-31 12:00:00"
```

---

## 4. Severity & Priority Filtering (`-p`)

Filter logs using systemd syslog priority levels:
- `0`: Emergency (`emerg`)
- `1`: Alert (`alert`)
- `2`: Critical (`crit`)
- `3`: Error (`err`)
- `4`: Warning (`warning`)
- `5`: Notice (`notice`)
- `6`: Informational (`info`)
- `7`: Debug (`debug`)

### Error Level and Higher
```bash
journalctl -u holonight-healthd.service -p err
```

### Priority Ranges (e.g., Warning through Error)
```bash
journalctl -u holonight-healthd.service -p warning..err
```

### Debug Level Output
```bash
journalctl -u holonight-healthd.service -p debug
```

---

## 5. Pattern Searching & Formatting

### Regex Keyword Search (`-g` / `--grep`)
Search for specific pattern matches in log messages:
```bash
journalctl -u holonight-healthd.service -g "HealthCheckJob|FilesystemScanner"
```

### Structured JSON Output
Format output as formatted JSON for external log ingestion or automated parsing:
```bash
journalctl -u holonight-healthd.service -o json-pretty
```

### Disable Pager
Output directly to standard stdout (useful for piping into `grep`, `awk`, or saved log files):
```bash
journalctl -u holonight-healthd.service --no-pager
```
