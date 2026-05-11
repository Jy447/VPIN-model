#!/bin/bash
# Download free (arXiv / open-access) papers into the Windows VPIN paper folder.
# Skips files that already exist.  Sleeps between requests to be polite to arXiv.

set -e
DEST='/mnt/c/Users/sunAr/Documents/sunArise/quant/paper/VPIN'
mkdir -p "$DEST"

dl () {
  local url="$1"
  local out="$2"
  if [ -f "$DEST/$out" ]; then
    echo "  [skip] $out (already on disk)"
    return 0
  fi
  echo "  fetch $out"
  curl -sL -A "Mozilla/5.0" "$url" -o "$DEST/$out.tmp" || { echo "  ERR $out"; rm -f "$DEST/$out.tmp"; return 1; }
  # Validate PDF magic
  if head -c 4 "$DEST/$out.tmp" | grep -q '%PDF'; then
    mv "$DEST/$out.tmp" "$DEST/$out"
    sz=$(stat -c%s "$DEST/$out")
    echo "  ok   $out ($sz bytes)"
  else
    echo "  BAD PDF: $out (saved as .html?)"
    rm -f "$DEST/$out.tmp"
  fi
  sleep 2
}

# --- Recent DL-on-LOB ---
dl "https://arxiv.org/pdf/2405.18935.pdf" "HLOB_2024_InformationPersistence.pdf"
dl "https://arxiv.org/pdf/2503.01891.pdf" "TLOB_2025_DualAttentionTransformer.pdf"
dl "https://arxiv.org/pdf/2403.09267.pdf" "Briola_2024_LOBFrame.pdf"

# --- Latency-aware MM (Cartea family) ---
dl "https://arxiv.org/pdf/2306.05822.pdf" "Cartea_Jaimungal_SanchezBetancourt_2023_LatencyLiquidityRisk.pdf"

# --- Hawkes ---
dl "https://arxiv.org/pdf/1612.09328.pdf" "Mei_Eisner_2017_NeuralHawkes.pdf"
dl "https://arxiv.org/pdf/1502.04592.pdf" "Bacry_Mastromatteo_Muzy_2015_HawkesHFFinance.pdf"
dl "https://arxiv.org/pdf/1809.03911.pdf" "Lu_Abergel_2018_MultivariateHawkesLOB.pdf"

# --- Generative LOB simulators ---
dl "https://arxiv.org/pdf/2204.05559.pdf" "Coletta_etal_2022_GANLOBSimulator.pdf"
dl "https://arxiv.org/pdf/2306.10226.pdf" "Lucchese_PakkanenVeraart_2023_DeepShorttermLOB.pdf"

# --- Latency / arms race ---
dl "https://faculty.chicagobooth.edu/-/media/faculty/eric-budish/research/aboquantifying.pdf" "Aquilina_Budish_ONeill_2022_QuantifyingHFTArmsRace_QJE_WP.pdf"
dl "https://arxiv.org/pdf/2402.10502.pdf" "Indriawan_Pascual_Shkilko_2024_LatencyRaceLiquidity.pdf"

# --- DeFi / AMM / MEV ---
dl "https://arxiv.org/pdf/1904.05234.pdf" "Daian_etal_2020_FlashBoys2_FrontrunningEth.pdf"
dl "https://arxiv.org/pdf/2403.03367.pdf" "Adams_Moallemi_2024_amAMM.pdf"
dl "https://arxiv.org/pdf/2104.13822.pdf" "Capponi_Jia_2021_AMMInformedTrading.pdf"
dl "https://arxiv.org/pdf/2502.04347.pdf" "Heimbach_etal_2024_MEVSurvey.pdf"

# --- Other RL-MM (not in folder) ---
dl "https://arxiv.org/pdf/2509.12456.pdf" "RLMM_2025_NonStationaryLOB.pdf"

# --- TradeFM / foundation models ---
# (TradeFM has no public PDF on arXiv as of writing; placeholder)

echo
echo "DONE.  Folder now contains:"
ls -la "$DEST" | tail -n +4 | awk '{print "  "$9, "("$5" bytes)"}' | grep -v '^  $'
