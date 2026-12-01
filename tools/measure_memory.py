#!/usr/bin/env python3
"""
Executa um comando com limite de address space e reporta wall time/RSS máximo.

Uso:
  measure_memory.py <limite-mb> <saida-json> <comando> [args...]
"""
import json
import os
import resource
import subprocess
import sys
import time


def main() -> int:
    if len(sys.argv) < 4:
        print(f"Uso: {sys.argv[0]} <limite-mb> <saida-json> <comando> [args...]", file=sys.stderr)
        return 1

    limit_mb = int(sys.argv[1])
    output_path = sys.argv[2]
    command = sys.argv[3:]
    limit_bytes = limit_mb * 1024 * 1024

    def apply_limit() -> None:
        resource.setrlimit(resource.RLIMIT_AS, (limit_bytes, limit_bytes))

    started = time.monotonic()
    try:
        proc = subprocess.Popen(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            preexec_fn=apply_limit,
        )
    except OSError as exc:
        print(f"exec failed: {exc}", file=sys.stderr)
        return 1

    stdout, stderr = proc.communicate()
    elapsed = time.monotonic() - started
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)

    result = {
        "command": command,
        "limit_mb": limit_mb,
        "rc": proc.returncode,
        "elapsed_seconds": elapsed,
        "maxrss_kb": usage.ru_maxrss,
        "stdout_tail": stdout.decode("utf-8", "replace")[-4000:],
        "stderr_tail": stderr.decode("utf-8", "replace")[-4000:],
    }

    os.makedirs(os.path.dirname(output_path), exist_ok=True)
    with open(output_path, "w", encoding="utf-8") as fp:
        json.dump(result, fp, indent=2, ensure_ascii=False)
        fp.write("\n")

    print(
        f"rc={proc.returncode} elapsed={elapsed:.3f}s "
        f"maxrss={usage.ru_maxrss / 1024:.1f}MiB output={output_path}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
