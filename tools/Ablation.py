#!/usr/bin/env python3
"""Same-session A/B/n frame-time comparison (docs/engine-kernel.md "프로파일러").

Runs every configuration once per round, rounds interleaved (so drift hits all alike), the same
scene each time (safety-test at 1388 m, 1600x900, vsync off, 600 frames of which the first 200
are warm-up), and reports per configuration the mean of the run means, the median / P95 / P99 /
max over all frames, and Welch's t against the first configuration.

    tools/Ablation.py <rounds> <name>=<executable>[,ENV=VALUE...] ...
    e.g. tools/Ablation.py 8 direct=build-direct/openTrainSim runtime=build/openTrainSim \\
              runtime-nogc=build/openTrainSim,PHX_GC_THREAD=off
         tools/Ablation.py 8 hud=build/openTrainSim,OTS_NO_HUD=-   (the HUD shown)
"""
import os, statistics, subprocess, sys, tempfile

def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    rounds = int(sys.argv[1])
    configs = []
    for arg in sys.argv[2:]:
        name, rest = arg.split("=", 1)
        parts = rest.split(",")
        env = dict(p.split("=", 1) for p in parts[1:])
        configs.append((name, parts[0], env))
    out = tempfile.mkdtemp(prefix="phx-ablation-")
    cfg = os.path.join(out, "bench.cfg")
    with open(cfg, "w") as f:
        f.write("[display]\nwidth = 1600\nheight = 900\nvsync = 0\n[render]\nframeGeneration = 0\n")
    means = {c[0]: [] for c in configs}
    frames = {c[0]: [] for c in configs}
    for r in range(rounds):
        for name, exe, env in configs:
            log = os.path.join(out, f"{name}-{r}.txt")
            e = dict(os.environ, OTS_NO_HUD="1", OTS_START_TRACK="1388", OTS_FRAME_LOG=log)
            e.update(env)  # (a configuration may override these; VALUE "-" removes the variable)
            for k in [k for k, v in e.items() if v == "-"]:
                del e[k]
            subprocess.run([exe, "examples/routes/safety-test.route.json", "--train", "examples/trains/test-emu", "--time", "12:00",
                            "--config", cfg, "--frames", "600"], env=e, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            v = [float(x) for x in open(log) if x.strip()] if os.path.exists(log) else []
            if v:
                means[name].append(sum(v) / len(v))
                frames[name].extend(v)
        print(f"round {r + 1}/{rounds}", file=sys.stderr)
    base = configs[0][0]
    print(f"{'config':<22}{'mean':>8}{'sd':>7}{'diff':>8}{'t':>6}{'median':>8}{'p95':>8}{'p99':>8}{'max':>8}   (ms, {rounds} runs each)")
    for name, _, _ in configs:
        m, b = means[name], means[base]
        if len(m) < 2:
            print(f"{name:<22} (no data)")
            continue
        mu, sd = statistics.mean(m), statistics.stdev(m)
        d = mu - statistics.mean(b)
        se = (statistics.variance(m) / len(m) + statistics.variance(b) / len(b)) ** 0.5
        f = sorted(frames[name])
        q = lambda p: f[min(len(f) - 1, int(len(f) * p))]
        print(f"{name:<22}{mu:8.3f}{sd:7.3f}{100 * d / statistics.mean(b):+7.1f}%{(d / se if se else 0):6.1f}{q(0.5):8.3f}{q(0.95):8.3f}{q(0.99):8.3f}{f[-1]:8.3f}")
    return 0

if __name__ == "__main__":
    sys.exit(main())
