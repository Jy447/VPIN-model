import numpy as np
from arch.bootstrap import StationaryBootstrap

# Your real daily P&Ls — 90 days
# daily_pnl = np.array([120, -80, 340, -50, 200, ..., 95])   # N = 90
daily_pnl = np.random.default_rng(0).normal(50, 200, size=90)

def sharpe(x):
    return x.mean() / x.std(ddof=1) * np.sqrt(252)

# Stationary bootstrap with mean block length = 5
bs = StationaryBootstrap(5, daily_pnl)

# Run 10,000 resamples
results = bs.apply(sharpe, reps=10_000)   # shape: (10000, 1)

# Empirical distribution of Sharpe
sharpes = results.flatten()

# 95% CI — just percentiles
lo, hi = np.percentile(sharpes, [2.5, 97.5])
point  = sharpe(daily_pnl)

print(f"Point estimate: {point:.2f}")
print(f"95% CI:         [{lo:.2f}, {hi:.2f}]")
