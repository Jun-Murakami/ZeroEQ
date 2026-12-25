// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami

// レベルメーターの目盛りの写像とバー 1 本の描画（VUMeter.tsx の各メーターと、React を通さず
// 描く OutputMeterWidget で共有）。コンポーネント以外の export は Fast Refresh のため別ファイル。
//  レンジは Threshold/Output フェーダー・GR メーターと揃えて 0..-30 dB。
//  中点(-15)に設定して VISUAL_EXPONENT=1 の線形マッピングになる（GR と視覚的に揃う）。
const MIN_DB = -30;
const TARGET_DB_AT_MID = -15;
const LINEAR_AT_TARGET = (TARGET_DB_AT_MID - MIN_DB) / (0 - MIN_DB);
export const VISUAL_EXPONENT = Math.log(0.5) / Math.log(Math.max(1e-6, LINEAR_AT_TARGET));

const dbToUnit = (db: number): number => {
  const clamped = Math.max(MIN_DB, Math.min(0, db));
  const linear = (clamped - MIN_DB) / (0 - MIN_DB);
  return Math.pow(linear, VISUAL_EXPONENT);
};
const dbToY = (db: number, h: number): number => h - dbToUnit(db) * h;

export const crisp = (v: number, dpr: number): number => Math.round(v * dpr) / dpr + 0.5 / dpr;

/**
 * レベルメーターのバー 1 本を描く（LevelMeterBar と、React を通さず毎フレーム描く
 * OutputMeterWidget で共有）。キャンバスのサイズはサイズが変わったときだけ設定し直す
 * （同じ値でも代入するとバッキングストアの作り直しになる）。
 */
export function paintLevelBar(canvas: HTMLCanvasElement, cssW: number, cssH: number, level: number): void {
  const dpr = Math.max(1, window.devicePixelRatio || 1);
  const pw = Math.round(cssW * dpr);
  const ph = Math.round(cssH * dpr);
  if (canvas.width !== pw || canvas.height !== ph) {
    canvas.width = pw;
    canvas.height = ph;
  }
  const ctx = canvas.getContext('2d');
  if (!ctx) return;
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.imageSmoothingEnabled = false;

  ctx.clearRect(0, 0, cssW, cssH);
  ctx.fillStyle = '#333';
  ctx.fillRect(0, 0, cssW, cssH);

  const grad = ctx.createLinearGradient(0, cssH, 0, 0);
  grad.addColorStop(0, '#4fc3f7');
  grad.addColorStop(0.6, '#4fc3f7');
  grad.addColorStop(0.8, '#ffeb3b');
  grad.addColorStop(1, '#ff5252');

  const clamped = Math.max(MIN_DB, Math.min(0, level));
  const yTop = dbToY(clamped, cssH);
  ctx.fillStyle = grad;
  ctx.fillRect(0, yTop, cssW, cssH - yTop);

  // GR メーターと同じ目盛り値（0 と最下端を省いた中間値）を、左側のみ短い線で引く。
  ctx.strokeStyle = '#666';
  ctx.lineWidth = 0.5;
  ctx.beginPath();
  [-3, -6, -9, -12, -18, -24].forEach((db) => {
    const ya = crisp(dbToY(db, cssH), dpr);
    ctx.moveTo(0, ya);
    ctx.lineTo(cssW * 0.25, ya);
  });
  ctx.stroke();
}
