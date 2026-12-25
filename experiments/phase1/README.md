# Archived Phase 1 Performance Evidence

The experimental CPU backends and their native measurement/preparation tools
have been removed. Files under `results/` remain historical evidence and must
not be used as current build inputs or runnable application configuration.

Two offline tools remain for reviewing compatible archived cohorts:

```sh
python3 experiments/phase1/audit_verification.py PATH_TO_ARCHIVED_COHORT
python3 experiments/phase1/analyze_results.py PATH_TO_ARCHIVED_COHORT
```

They read recorded JSON/JSONL data and write analysis reports into the selected
cohort directory. They do not compile code, execute guests, or control Simulator.
The design and review documents in this directory are historical context.
Current execution uses the full-system C interpreter or native-kernel Kernarium
interpreter; see the repository README for current tooling.
