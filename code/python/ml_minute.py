"""
ML on minute-bar microstructure features.

Three tasks:
  1. Regression — predict next-minute realized vol (HAR-RV-style).
  2. Regression — predict next-minute log return.
  3. Classification — predict next-minute return SIGN (binary).

Models:
  - Ridge regression (closed-form, numpy)  — for the regression tasks
  - Logistic regression (gradient descent, numpy) — for the sign task

Walk-forward split: first 70% of minutes are train, last 30% are test.
Standardization fitted on TRAIN only, applied to both.

Baselines for honest comparison:
  - persistence (predict y = last_ret or last_rv)
  - majority class (predict y_sign = sign of train median ret)
"""
from __future__ import annotations

import argparse
import csv
import math
from pathlib import Path

import numpy as np


FEATURE_COLS = [
    "ret_1m", "rv", "n_trades", "vol", "aggressor_buy_pct", "sv_imb",
    "mean_trade_size", "max_trade_size", "vpin",
    "ret_lag1", "ret_lag5", "ret_lag15",
    "rv_lag1", "rv_lag5",
    "sv_imb_lag1", "sv_imb_lag5",
]


def load_features(dir_: Path):
    files = sorted(dir_.glob("feat_*.csv"))
    rows = []
    for f in files:
        with f.open() as fh:
            for r in csv.DictReader(fh):
                rows.append(r)
    if not rows:
        raise SystemExit(f"no feature CSVs in {dir_}")
    return rows


def to_xy(rows, target):
    X = np.array([[float(r[c]) for c in FEATURE_COLS] for r in rows], dtype=np.float64)
    y = np.array([float(r[target]) for r in rows], dtype=np.float64)
    return X, y


def standardize(X_train, X_test):
    mu = X_train.mean(axis=0)
    sd = X_train.std(axis=0)
    sd[sd == 0] = 1.0
    return (X_train - mu) / sd, (X_test - mu) / sd, mu, sd


def add_intercept(X):
    return np.hstack([np.ones((X.shape[0], 1)), X])


def ridge_fit(X, y, lam=1.0):
    Xi = add_intercept(X)
    n, d = Xi.shape
    A = Xi.T @ Xi + lam * np.eye(d)
    A[0, 0] -= lam              # don't regularize the intercept
    b = Xi.T @ y
    return np.linalg.solve(A, b)


def ridge_predict(X, beta):
    return add_intercept(X) @ beta


def r2(y_true, y_pred):
    ss_res = float(((y_true - y_pred) ** 2).sum())
    ss_tot = float(((y_true - y_true.mean()) ** 2).sum())
    return 1.0 - ss_res / ss_tot if ss_tot > 0 else 0.0


def logistic_fit(X, y, lam=1.0, lr=0.05, n_iter=600):
    """y ∈ {0, 1}. Standard binary logistic with L2 penalty (intercept exempt)."""
    Xi = add_intercept(X)
    n, d = Xi.shape
    beta = np.zeros(d)
    for _ in range(n_iter):
        z = Xi @ beta
        p = 1.0 / (1.0 + np.exp(-np.clip(z, -30, 30)))
        grad = Xi.T @ (p - y) / n + lam * beta / n
        grad[0] -= lam * beta[0] / n   # don't regularize intercept
        beta -= lr * grad
    return beta


def logistic_predict_prob(X, beta):
    z = add_intercept(X) @ beta
    return 1.0 / (1.0 + np.exp(-np.clip(z, -30, 30)))


def hit_rate(y_true_signed, y_pred_signed):
    return float((y_true_signed == y_pred_signed).mean())


def task_regression(X_tr, y_tr, X_te, y_te, label, lam=1.0):
    X_tr_s, X_te_s, _, _ = standardize(X_tr, X_te)
    beta = ridge_fit(X_tr_s, y_tr, lam=lam)
    pred_tr = ridge_predict(X_tr_s, beta)
    pred_te = ridge_predict(X_te_s, beta)
    print(f"\n--- {label}  (Ridge λ={lam}) ---")
    print(f"  train R²={r2(y_tr, pred_tr):+.4f}   test R²={r2(y_te, pred_te):+.4f}")
    # Top features by |coef|
    coefs = beta[1:]
    order = np.argsort(-np.abs(coefs))
    print("  top 6 features by |coef|:")
    for idx in order[:6]:
        print(f"    {FEATURE_COLS[idx]:20s}  coef={coefs[idx]:+.4f}")


def task_classification(X_tr, y_tr_sign, X_te, y_te_sign, label, lam=1.0):
    X_tr_s, X_te_s, _, _ = standardize(X_tr, X_te)
    y_tr_01 = (y_tr_sign > 0).astype(np.float64)
    y_te_01 = (y_te_sign > 0).astype(np.float64)

    beta = logistic_fit(X_tr_s, y_tr_01, lam=lam)
    p_tr = logistic_predict_prob(X_tr_s, beta)
    p_te = logistic_predict_prob(X_te_s, beta)
    pred_tr_sign = np.where(p_tr > 0.5, 1, -1)
    pred_te_sign = np.where(p_te > 0.5, 1, -1)
    print(f"\n--- {label}  (Logistic λ={lam}) ---")
    print(f"  train hit rate = {hit_rate(y_tr_sign, pred_tr_sign):.4f}")
    print(f"  test  hit rate = {hit_rate(y_te_sign, pred_te_sign):.4f}")
    print(f"  test  base-rate (always +) = {(y_te_sign > 0).mean():.4f}")
    # Feature importance
    coefs = beta[1:]
    order = np.argsort(-np.abs(coefs))
    print("  top 6 features by |coef|:")
    for idx in order[:6]:
        print(f"    {FEATURE_COLS[idx]:20s}  coef={coefs[idx]:+.4f}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("dir", type=Path, help="dir of feat_YYYY-MM-DD.csv")
    ap.add_argument("--train-frac", type=float, default=0.70)
    ap.add_argument("--lam-ridge", type=float, default=10.0)
    ap.add_argument("--lam-logit", type=float, default=10.0)
    args = ap.parse_args()

    rows = load_features(args.dir)
    n = len(rows)
    split = int(n * args.train_frac)
    print(f"loaded {n:,} minute rows; train={split:,}  test={n-split:,}")

    # --- Task 1: predict next-min RV ---
    X_rv, y_rv = to_xy(rows, "y_rv")
    task_regression(X_rv[:split], y_rv[:split], X_rv[split:], y_rv[split:],
                    label="Next-minute realized vol", lam=args.lam_ridge)
    # Persistence baseline: predict y_rv = today's rv
    bp = X_rv[split:, FEATURE_COLS.index("rv")]
    print(f"  baseline (persistence rv→y_rv) test R² = {r2(y_rv[split:], bp):+.4f}")

    # --- Task 2: predict next-min log return ---
    X_r, y_r = to_xy(rows, "y_ret")
    task_regression(X_r[:split], y_r[:split], X_r[split:], y_r[split:],
                    label="Next-minute log return", lam=args.lam_ridge)
    bp_r = np.zeros_like(y_r[split:])  # zero-prediction baseline
    print(f"  baseline (predict 0) test R² = {r2(y_r[split:], bp_r):+.4f}")

    # --- Task 3: predict next-min return SIGN ---
    X_s, y_s = to_xy(rows, "y_sign")
    task_classification(X_s[:split], y_s[:split], X_s[split:], y_s[split:],
                        label="Next-minute return SIGN", lam=args.lam_logit)


if __name__ == "__main__":
    main()
