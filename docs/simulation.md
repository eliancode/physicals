# Simulation

A part exists twice: once as a physical object, and once as its digital model, simulations and the models of what it
touches. The two should stay closely connected. Simulation is one way to learn something about the physical part
before printing it. It is **optional**: an agent uses it when it can answer a real question about the part, and skips it
otherwise.

The server installs and runs off-the-shelf simulation engines itself, and draws the result as a card in the chat. This
page describes what is built and the decisions behind it. What is not built yet is in the [roadmap](roadmap.md).

## When to simulate

The agent decides, following the rules below. Nobody approves a run, but every run states why it exists (see
[Every run says why](#every-run-says-why)), and the person sees that on the card.

Simulating everything would give the best answers, but it would usually not be worth it. Setting up a model costs
tokens, a run costs time and computing power, and some problems cannot be simulated well at all. So simulation is used
**partially**: only where it proves something that matters for this part.

### Skip it

- **Parts with no technical function.** Decorations, figures, signs, a Christmas ornament. If it only has to look
  right, look at it in the CAD viewer.
- **Simple parts that existing designs already solve.** A cable clip, a spacer, a hook for a light coat. Proven
  dimensions and the design rules in the briefing are enough.
- **When a test print answers faster.** A 10 minute print of the critical section often beats an hour of setting up a
  model. Fit is almost always checked this way ([context modeling and fit tests](#context-modeling-and-fit-tests)).
- **When the result would change nothing.** If no outcome of the run would change the design, the material or the
  print orientation, do not run it.

### Use it

- **The part carries a load and a failure matters**: a bracket, a hinge, a mount, something that holds weight or
  takes impact, or a part that is expensive or slow to reprint.
- **The question is hard to test by printing**: airflow through a duct, heat near a motor or a lamp, a snap fit's
  strain, how a flexible part deforms.
- **Comparing variants**: rib or no rib, 3 or 4 walls, which of two shapes guides the air better. A relative answer
  is often more reliable than an absolute one.

### How much

The smallest model that answers the question:

1. A hand calculation, if one settles it (a beam formula, a pressure drop).
2. Only the critical feature, not the whole assembly: the clip, the hinge pin, the duct's bend.
3. Linear and static before nonlinear or transient, 2D before 3D when the geometry allows it, a coarse mesh before a
   fine one.

### Every run says why

`run_simulation` refuses a run without a `question` (what the run should find out, at most 200 characters), a
`decision` (what changes depending on the answer, at most 200) and its `assumptions` (load, fixation, material values,
at most 400). The run record keeps them. The card shows them next to the result, with a verdict.

### Results are estimates

A printed part is not the solid, uniform material most solvers assume. It is weaker between layers, and its infill
and walls matter. So the agent uses the weaker values for the layer direction and a safety factor, and says so in the
assumptions. A simulation narrows the choice. A print still decides.

## Context modeling and fit tests

This is a modeling technique, not a simulation, and it belongs to every part that has to fit something.

**Model what the part fits around, then the part.** For a phone case, the agent first models the phone and the cable
plug as their own CAD bodies, from measurements the person takes. It then designs the case around them: the case is
built from those bodies plus clearance, never from numbers typed into the case alone. Example: a phone case needed two
prints with feedback in between. With the phone and the plug modeled first, the cutouts follow from where the port and
buttons really are.

- **The context models are CAD like the part.** By default they live next to it (`cad/<part>/context/<object>.py`),
  with each measurement and where it came from in the part's log. A context model that several parts use can move to
  a shared place in the project. Measured objects can later become part of the [digital twin](roadmap.md).
- **Check the fit in CAD first.** The part and its context must not intersect, and the clearance at each interface
  (port, buttons, the snap edge) is measured in the model, not guessed.
- **Then a fit test.** Print only the critical section (a ring around the buttons, the corner with the port, a short
  piece of the snap edge) before the whole part. It takes minutes, and it tests the printer's real tolerances, which no
  model knows. One change per fit test, so the log says what helped.

The context models are also what `show_simulation` draws around a result, faintly (see [the card](#the-simulation-card)).

## The runner

The server installs and runs the engines, and it is a reliable runner, not a thin wrapper. Agents write the inputs
themselves, in the engines' own formats. There are no tools for one kind of object and no custom solvers.

### Principles

- **Our own installer.** No `pixi`, `conda` or `pip` process, and no solver. Each engine has a lockfile
  (`server/src/sims/locks/`) that names every package and its SHA-256, so every install is the same, and a new engine
  version needs a new list. Most packages come from conda-forge. Two backends cover what conda-forge does not have: a
  **PyPI** backend for Taichi (wheels only, no source builds) and a **source** backend for Elmer FEM (an archive pinned
  by SHA-256, built with the catalog's commands in the engine's environment).
- **Nothing implicit.** A run on an engine that is not installed fails with `not_installed` and the exact
  install call. Only `install` installs, and nothing is downloaded by a run.
- **Installed means verified.** An engine counts as installed once its smoke check passes and its receipt is written.
  An interrupted or failed install shows as `broken`.
- **One store per user, no sudo.** Under the server's data directory, shared by every agent, project and
  the CLI. A copy found on the system is reported as a system copy and never used or changed.
- **Agents may do everything the CLI can.** Limits are enforced at the call, for agents and the person
  alike: an install needs twice the engine's approximate size free on disk; an engine a run uses cannot be uninstalled;
  at most `max_parallel_runs` runs go at once; an agent's folder must be inside the project `roots`.
- **Not a sandbox.** A run is a program from the engine's environment, run as the person's OS user with a clean
  environment. The fences prevent mistakes. See [safety.md](safety.md#the-simulation-runner).

### Catalog

One TOML file per engine in `server/sims/`, compiled into the binary and checked by a test. Each holds the id, the
pinned version, the packages (conda specs, PyPI requirements, or a source archive with its build commands), the programs
a run may start, the smoke check, the GPU need, the approximate size, the result formats with a line on how to write
them for the card, and notes for agents (under 1500 characters). `server/sims/calculix.toml` is a good model to read.

- After changing an engine's version or specs, run `cd server && make lock-sims && build/debug/lock-sims ENGINE`.
- It needs micromamba on the `PATH` or `--solver PATH`; it reads package indexes and PyPI and downloads no package.
- `src/sims/locks/<platform>/<id>.json` assumes x86-64-v3 or an Apple M1, the oldest glibc or macOS that solves, and no
  GPU; `<id>.cuda.json` adds a GPU. A program has the lockfiles of its own platform inside.
- `platforms` in the engine's TOML file lists where it can be installed: each needs a lockfile. The workflow
  `simulators` installs every engine for macOS and Windows and runs its check. It downloads a lot, so it runs only when
  somebody starts it.
- A new engine also goes into `src/sims/catalog.c`, `src/sims/lock.c`, `tests/sims/install_machine.c` and, for a GPU build from conda, `CUDA_BUILDS` in `dev/lock_sims.c`.
- Check the locks with `make test-sims T=install_machine`, then install the engine once.

### Engines

Seventeen engines, with their pinned versions. All run on Linux (x86-64). On **macOS** (Apple silicon) there are
thirteen: all but Code_Aster, Elmer FEM, OpenFOAM and SU2. On **Windows** (x86-64) there are eleven: those without
FEniCSx and Genesis. The missing ones have no packages there that fit together, or, like Elmer FEM, are built from source
with tools of Linux. For Macs with an Intel processor and for ARM computers with Linux or Windows there are none yet.
`list_simulators` shows only what the computer can install and names the rest.

| Engine | Version | Domains | Programs | Installed from |
|---|---|---|---|---|
| CalculiX | 2.24 | FEA, thermal | `ccx` | conda-forge |
| FEniCSx | 0.11.0 | FEA, thermal | `python`, `mpirun` | conda-forge |
| Code_Aster | 18.1.17 | FEA | `run_aster` | conda-forge |
| scikit-fem | 12.0.2 | FEA, thermal | `python` | conda-forge |
| SfePy | 2026.3 | FEA, thermal | `python`, `sfepy-run` | conda-forge |
| Elmer FEM | 26.2.1 | FEA, thermal | `ElmerSolver`, `ElmerGrid` | conda-forge build tools, **source** archive |
| OpenFOAM | 2412 | CFD | any program in its `bin/` | conda-forge |
| SU2 | 8.5.0 | CFD | `SU2_CFD`, `SU2_DEF`, `SU2_SOL` | conda-forge |
| MuJoCo | 3.17.0 | motion | `python` | conda-forge |
| Project Chrono | 10.0.0 | motion, soft bodies | `python` | conda-forge |
| PyBullet | 3.25 | motion | `python` | conda-forge |
| Genesis | 1.5.1 | motion, soft bodies (GPU optional) | `python` | conda-forge |
| NVIDIA Warp | 1.20.0 | motion, soft bodies (GPU optional) | `python` | conda-forge |
| Taichi | 1.7.4 | motion, soft bodies (GPU optional) | `python` | conda-forge, Taichi from **PyPI** |
| Gmsh | 4.15.2 | meshing | `gmsh`, `python` | conda-forge |
| meshio | 5.3.5 | meshing, results | `meshio`, `python` | conda-forge |
| PyVista | 0.49.3 | meshing, results | `python` | conda-forge |

The Python FEA engines (FEniCSx, scikit-fem, SfePy) also install `numpy`, `meshio` and the Gmsh Python module. Coupling
between engines is not built; see the [roadmap](roadmap.md).

### Runs

- A run starts its program directly, without a shell, in its own process group. Its output goes to `stdout.log` and
  `stderr.log` in the run's folder.
- Time limit: 600 s by default, 86 400 s at most. `cancel` sends SIGTERM, then SIGKILL after 10 s.
- States: `running`, `succeeded`, `failed`, `timed_out`, `cancelled`, `lost` (the server restarted during the run).
- The result lists the files the run created or changed, the exit code, the duration and the end of each log. The call
  waits up to `wait_s` (60 s by default, 300 s at most) and then returns the run id, so an agent is not blocked.
- A zero exit code is not always success. The usage notes say what to search for in the output.

### Tools

| Tool | Capability | What it does |
|---|---|---|
| `list_simulators` | `read_workspace` | The catalog with status, size and GPU need; filter by domain |
| `simulator_info` | `read_workspace` | One engine: version, programs, status, last install, usage notes, how its results reach the card |
| `install_simulator` | `simulate` | Installs one engine (`force` to reinstall) |
| `uninstall_simulator` | `simulate` | Removes it; refused while a run uses it |
| `run_simulation` | `simulate` | Starts one program in a project folder, with its question, decision and assumptions |
| `simulation_status` | `read_workspace` | One run by id, or the recent ones |
| `cancel_simulation` | `simulate` | Stops a running run |
| `clean_simulator_cache` | `simulate` | Empties the package cache; files installed engines use stay. Refused during an install |
| `show_simulation` | `read_workspace` | Draws the result card for the person |

`simulate` is granted by the `design` and `plan` modes ([architecture](architecture.md#permissions-capabilities-not-roles)).
In `ask` mode the agent can read status and results but not install or run anything.

## The simulation card

The viewer draws the result, the same MCP App as the model and G-code cards ([the viewer](agents.md#the-viewer)). It
updates itself and follows the theme. The agent chooses what to show; the card does the drawing.

**One card per question.** `show_simulation` is called when a result is worth showing, not after every run. The
question, decision and assumptions come from the run's record, so the agent cannot change them.

### What the agent configures

Every limit is enforced by the tool.

- **View**, **title** (80 characters), **verdict** (`ok`, `fails`, `unclear`) and **reason** (one line, 160 characters).
- **Results**: one file, or 2 to 4 for `compare`, each by `run_id` and path, with a label.
- **Fields** (at most 4): the array, a component (`auto`, `magnitude`, `x`, `von_mises`, principal stresses, …), a
  label, a unit and a `factor` (`1e-6` turns Pa into MPa).
- **Scale**: `auto`, `fixed`, or `limit` with the allowable value, which highlights everything above it.
- **Deformation** (by default the largest displacement is about 8 % of the model's size), **sections** (at most 3),
  **streamlines** (at most 64 seeds), **step**, **animate**, **camera**, **labels** (at most 5, 40 characters each).
- **Context** (at most 4 STL files drawn faintly, such as the phone a case goes around).

| View | For | What it draws |
|---|---|---|
| `field` | FEA, thermal | The part coloured by a field, optionally the deformed shape |
| `flow` | CFD | The part faint, with section planes and streamlines |
| `motion` | Multibody, soft bodies | Bodies or particles over time, with a timeline |
| `plot` | Any | Values over time or a parameter, with a hover readout |
| `compare` | Any | Two to four variants side by side on one shared scale |

Every card shows the question, decision, assumptions, verdict and the conversion notes (for example, steps thinned).

### Colours

The colour scale is fixed, not taken from the theme: viridis for values, a cool-to-warm diverging map for signed values.
A stress plot means the same in a light and a dark theme. The frame and text follow the theme. Without WebGL the summary,
legend and plot still show.

### Formats and limits

The card reads VTK XML (`.vtu`, `.vtp`), legacy `.vtk`, `.pvd` and `.series` time series, CalculiX `.frd`, the JSON
format below, and `.csv` for plots (first column x, units in brackets in the header). A volume mesh is drawn by its
outer surface, cell values are averaged to points, and steps are thinned evenly, keeping the first and the last, with a
note. A result over 6 million numbers or 2 GB is refused with a message on how to make it smaller. Coordinates are Z up.

For motion and plots a script can write the JSON format directly:

```json
{"format": "physical-sim-result", "version": 1, "times": [0.0, 0.01],
 "bodies": [{"name": "block", "shape": {"type": "box", "size": [10, 10, 10]},
             "poses": [[0, 0, 5, 1, 0, 0, 0], [0, 0, 4.8, 1, 0, 0, 0]]}]}
```

A body's shape is a box, sphere, capsule, cylinder or mesh. Each step has a pose: position `x y z`, then the
orientation as a quaternion `qw qx qy qz`. Particle sets and series follow the same pattern.

The card fetches its data in pages of at most 150 000 numbers through the viewer's `preview_data` tool (`kind:
simulation`), with `GET /viewer/data` on the server as the fallback, as for the G-code view.

## From the command line

`physical-server sim` works on the same store as the agents, with the server running or not:

```sh
physical-server sim list [--domain fea] [--installed]
physical-server sim install calculix gmsh          # asks first; --yes skips, --force reinstalls
physical-server sim run --cwd study1 --question "Does the clip hold 20 N?" \
  --decision "If not, add a rib" --assumptions "20 N at the tip, base fixed, PETG 1.9 GPa" calculix ccx -i job
physical-server sim run --detach ...              # returns at once; then: sim status <run_id>
physical-server sim runs | status <run_id> | cancel <run_id>
physical-server sim result job.frd --field stress:von_mises   # what the card would read
physical-server sim verify | info | uninstall | gc            # see sim --help
```

Options go before the program; everything after it is passed to the program. The CLI has no `roots` fence: the person
picks the folder. `--cwd` defaults to the current folder, and `--timeout` is in seconds.

## The print itself is not simulated

Predicting how the printer prints a part (warping, sagging overhangs, weak layers) is not simulated. The slicer already
says whether a part can be printed, and no available model predicts the rest well enough to be worth it.

What is built instead is an optional [print log](print-log.md): a record of each print and how it turned out, with photos
if you want them. It is off by default and stays on your computer.
