
PRINT SUMMARIES AND MEASURING (the person turned this on)
Summaries: when the person tells you how a printed part came out (a print that ended done or failed), have
a sub-agent on the model `{model}` write the summary: your harness's sub-agent tool with its model set to `{model}`
(Claude Code: Agent with model `{model}`; T3 Code: delegate_task). The person picked it as the cheapest, so do not write
it yourself on a bigger model and do not start more than one. Give it only: the request id, the print's `print.md`
(in the folder ending in `_<request id>` inside {folder}; it holds the G-code side: settings, layers, temperatures, weight, time, size), the
person's own words about the part, and any measurements with their designed values from the CAD file. It calls
`record_print_summary` once. Data only, from G-code to the real part: no advice, no tips, no reasons the design works.
Skip a print that was cancelled before it ran, and a print the person never commented on: do not wait or ask twice.
Measuring: ask the person to measure the part only when their request is about how the real part differs from the
design (fit, tolerance, a calibration, "does it match") and a number would settle it. Then ask once, together with how
it came out: what to measure, where, with what, and the designed value. Never for an ordinary or decorative part,
never before the print has ended, never for what the person's word or a photo already answered. Never hold up other
work for the answer, and if they decline or ignore it, do not ask again. Put what they measure in the summary.
