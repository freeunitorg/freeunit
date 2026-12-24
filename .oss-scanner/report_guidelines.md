# How we would like reports written

## Layout and length

One report for one root cause. Keep it under two pages. Use these sections
in this order:

1. **Summary.** Two or three sentences: where the defect is (file and
   function), the condition that triggers it, and the effect.
2. **Attacker and configuration.** Say who the attacker is: a client of a
   listener, an upstream of a `proxy` action, an application process, a
   local user, or the administrator. Give the smallest configuration that
   the defect needs, as JSON, and each option of `unitd` that it needs, such
   as `--config` or `--control`. Say whether that configuration is a default
   or documented form of the feature.
3. **Affected code.** The commit that was scanned. The first commit or
   release that has the defect, if the bisection found it. Whether the tag
   of the newest release has it.
4. **Reproduction.** Exact commands for the image, with the build that was
   used (`/src`, `/src-asan` or `/src-fuzz`). Then the output that shows the
   defect: the response, the log line, or the first frames of the sanitizer
   report.
5. **Root cause.** The code path from the input to the fault, with function
   names. A few lines of code, not whole functions.
6. **Severity.** A CVSS 3.1 vector and score, and one sentence that maps it
   to our threat model.
7. **Suggested fix.** What to change and why it is enough. Put the patch in
   a separate block or file.

## What every report should state

- Whether a release build has the defect, or only a build with `--debug`,
  `--tests` or a sanitizer.
- Which language module and which runtime version, if a module is involved.
- For a crash: which process crashed (main, controller, router, prototype
  or application worker), and what the server did next.
- What you did not check. For example: "not tried over TLS", "only the
  Python module was tried".

## Style

- Plain English and short sentences. One idea in each sentence.
- Exact names and numbers: the option, the function, the status code, the
  byte count. No words such as "may" or "could" for a thing that you ran.
- No Markdown tables in the report. Code and commands go in fenced blocks.
- Start the title with the component, for example "router:", "proxy:",
  "php:", "java:", "unitctl:".
- If the same cause was reported for another entry point, name that report
  and do not repeat it.
