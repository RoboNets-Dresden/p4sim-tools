# Sweeps

A sweep runs a [scenario](scenario.md) with each combination of the values you give, and writes one table, `sweep.csv`, with a row for each run: its values and a summary of its results.

```yaml
scenario: ../scenarios/dctcp-web-search.yaml

vary:
  tcp.congestion: [dctcp, cubic]
  workloads[0].load: [0.3, 0.9]
  run: [1, 2]

summary:
  slowdown_p99: {in: fct, slowdown: p99}
  lost_packets: {in: flows, lost_packets: sum}

jobs: 4
```

This sweep, [`examples/sweeps/dctcp-cubic.yaml`](../examples/sweeps/dctcp-cubic.yaml) with fewer columns, has 2 × 2 × 2 = 8 runs, 4 at a time.

## Running a sweep

```
python3 contrib/p4sim-tools/python/p4sim_scenario.py sweep my-sweep.yaml
```

| Option | Meaning |
|---|---|
| `--out DIR` | the folder of the results, instead of `out` |
| `--jobs N`, `-j N` | runs at the same time, instead of `jobs` |
| `--no-build` | do not build ns-3 first |
| `--dry-run` | check the runs and list them, without running them |
| `--ns3 DIR` | the folder of ns-3, as for `run` |

The tool reads the sweep and its scenario, and checks the scenario of each run against the schema before it runs any. It builds ns-3 once, then runs the runner `p4sim-scenario` for each run, `jobs` at a time, and prints a line for each run as it ends:

```
sweep dctcp-cubic: 8 runs of contrib/p4sim-tools/examples/scenarios/dctcp-web-search.yaml, 4 at a time, results in p4sim-results/dctcp-cubic
  runs/000  tcp.congestion=dctcp workloads[0].load=0.3 run=1  ok  5.6 s
  runs/002  tcp.congestion=dctcp workloads[0].load=0.9 run=1  ok  5.8 s
  ...
p4sim-results/dctcp-cubic/sweep.csv: 8 runs: 8 ok
```

A run that fails shows the end of what the runner said; the rest of it is in `run.log` in the folder of the run. The tool exits with 0 when each run ran and its checks hold, 3 when each ran and a check of [`expect`](scenario.md#expect) does not hold in some, and 1 when a run failed or for a mistake in the sweep. Ctrl-C stops the runs; `sweep.csv` keeps those that ended.

## The keys

| Key | | Meaning |
|---|---|---|
| `scenario` | required | the scenario file, relative to the folder of the sweep |
| `vary` | required | places in the scenario, each with a list of values: each combination of them is a run |
| `set` | | places in the scenario, each with one value, the same in each run |
| `summary` | | the columns of `sweep.csv` after the values, from the results of each run |
| `jobs` | | the runs at the same time (default: 1); each run takes a core, and more with [`parallel.threads`](scenario.md#parallel) |
| `out` | | the folder of the results, relative to the folder the tool runs in (default: `p4sim-results/<name of the sweep file>`) |

### Places

A place is the keys and list items on the way to a value of the scenario: `stop`, `tcp.congestion`, `workloads[0].load`, `topology.spines`, `topology.switch_attributes.QueueBufferSize`. Its value replaces what the scenario has there, a whole mapping or list too, such as `routing` or `expect`. A place whose mappings are missing makes them (`tcp.congestion` in a scenario without `tcp`); an item of a list must be there. Paths in the values are relative to the folder of the scenario, as in the scenario.

The places of `vary` cannot be inside each other. A place of `vary` can be inside a place of `set`, which `set` gives first: `set: {tcp: {min_rto: 5ms}}` with `vary: {tcp.congestion: [dctcp, cubic]}`.

The runs are the combinations of the values of `vary`, numbered from 0, with the last place changing fastest: `tcp.congestion=dctcp workloads[0].load=0.3 run=1`, then `run=2`, then `workloads[0].load=0.9 run=1`, ...

To repeat a scenario with other random numbers, vary `run` and keep `seed`, as ns-3 recommends ([random variables](https://www.nsnam.org/docs/manual/html/random-variables.html)). The checks of the scenario (`expect`) are made in each run; where they hold only for the values of the scenario, give each run other checks or none with `set`, as the example does: `set: {expect: []}`.

### summary

```yaml
summary:
  flows: {in: fct}                                    # the number of rows
  unfinished: {in: fct, where: {end_ns: ""}}          # the flows that did not end
  slowdown_median: {in: fct, slowdown: median}
  short_slowdown_p99: {in: fct, where: {size_bytes: {max: 100000}}, slowdown: p99}
  drops: {in: queues, where: {event: drop}}
```

Each key is a column of `sweep.csv`: a name with a letter, then letters, digits, `_`, `.` and `-`, which is not `dir`, `status`, `wall_time_s` or a place of `vary`. Its value takes the rows of a results file, as a check of [`expect`](scenario.md#expect) does, and gives one number:

| Key | Meaning |
|---|---|
| `in` | the results file without `.csv`: `apps`, `flows`, `streams`, `queues`, `queue_depth`, `counters`, `registers`, `int` or `fct` |
| `where` | the rows whose columns have these values, as in `expect` (default: all rows) |
| a column of the file | its `min`, `max`, `mean`, `median`, `sum` or a percentile such as `p99` over these rows, as `expect` computes them: percentiles by nearest rank, without the empty cells |

Without a column, the value is the number of rows. A value has up to six decimals. It is empty when no row has a number in the column, when the run failed, and when the run did not write the file (the tool says so).

## Results

The tool writes into `out`:

| File | Contents |
|---|---|
| `sweep.csv` | a row for each run |
| `sweep.yaml`, `scenario.yaml` | the sweep and its scenario as written (`.json` for JSON files) |
| `runs/<number>/` | the [results](scenario.md#results) of each run, its scenario as it ran (`scenario.json`) and what the runner said (`run.log`) |

A sweep starts with an empty `runs` folder: it removes the runs of an earlier sweep into the same `out`.

`sweep.csv` has the columns `dir` (the folder of the run, such as `runs/003`), the places of `vary` with the values of the run (a mapping or a list as JSON), `status` (`ok`, `checks do not hold` or `failed`), `wall_time_s` (the time of the run on the clock, with the start of ns-3; runs at the same time slow each other down, so measure times with `jobs: 1`), and those of `summary`. Its rows are in the order of the runs; the tool writes it again after each run.

```
dir,tcp.congestion,workloads[0].load,run,status,wall_time_s,slowdown_p99,lost_packets
runs/000,dctcp,0.3,1,ok,5.6,11.834,0
runs/001,dctcp,0.3,2,ok,10.0,8.803,47
runs/002,dctcp,0.9,1,ok,5.8,23.3,0
runs/003,dctcp,0.9,2,ok,9.2,11.886,0
runs/004,cubic,0.3,1,ok,6.1,19.425,50
runs/005,cubic,0.3,2,ok,9.9,6.707,70
runs/006,cubic,0.9,1,ok,6.2,150.799,70
runs/007,cubic,0.9,2,ok,9.1,8.913,133
```

`sweep.csv` reads into pandas, R, gnuplot or a spreadsheet as it is; the runs of one combination of values differ only in `run`.
