# Adoption evidence

Phase 15 counts a project only when it is an independent project with a
`kirn.toml` manifest. Kirn's own `examples/`, `tests/`, `tools/`, and duplicate
checkouts are excluded. This prevents internal fixtures from being presented as
external adoption.

Run the read-only audit against one or more workspace roots:

```sh
python3 scripts/adoption_audit.py --json ~/Projects
```

To also check each discovered project entry without modifying it:

```sh
python3 scripts/adoption_audit.py --kirn ./build/kirn ~/Projects
```

The report includes each project path, Git remote, entry point, and check result.
The v1.0 milestone requires 25 independent projects with verifiable evidence;
an empty report is a real zero, not a passing substitute.
