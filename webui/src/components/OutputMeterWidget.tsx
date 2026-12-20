// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
import { useEffect, useLayoutEffect, useRef } from 'react';
import { Box } from '@mui/material';
import { juceBridge } from '../bridge/juce';
import { paintLevelBar } from './levelMeterPaint';
import type { MeterUpdateData } from '../types';

// ============================================================================
// OUT L/R ピークメーター + dB 目盛りを独立して描画する widget。
//  目的: App から 30Hz の meterUpdate 購読を切り出し、App ツリー全体の
//        再レンダ頻度を下げる。メーター値の state は本コンポーネントに閉じる。
//  props: height (= スペアナ縦に追従させるため親から渡す)
// ============================================================================

interface Props {
  height: number;
}

// dB → canvas Y。ZeroComp LevelMeterBar と同じ -30..0 線形マップ。
const MIN_DB = -30;

const BAR_W = 20;
/** これ未満の変化では描き直さない（dB）。 */
const REDRAW_DB = 0.05;

export function OutputMeterWidget({ height }: Props) {
  // メーター値は React の state にしない: meterUpdate（30 Hz）ごとに再レンダせず、
  // rAF で 2 本のバーのキャンバスへ直接描く（値が変わったバーだけ）。
  const leftRef = useRef<HTMLCanvasElement | null>(null);
  const rightRef = useRef<HTMLCanvasElement | null>(null);
  const levelsRef = useRef({ left: -60, right: -60 });
  const drawnRef = useRef({ left: Number.NaN, right: Number.NaN });
  const heightRef = useRef(height);
  const pendingRef = useRef(false);
  const meterRafRef = useRef<number | null>(null);

  const paint = (force: boolean) => {
    const h = heightRef.current;
    const { left, right } = levelsRef.current;
    const drawn = drawnRef.current;
    if (leftRef.current && (force || !(Math.abs(left - drawn.left) < REDRAW_DB))) {
      paintLevelBar(leftRef.current, BAR_W, h, left);
      drawn.left = left;
    }
    if (rightRef.current && (force || !(Math.abs(right - drawn.right) < REDRAW_DB))) {
      paintLevelBar(rightRef.current, BAR_W, h, right);
      drawn.right = right;
    }
  };
  const paintRef = useRef(paint);
  useLayoutEffect(() => {
    paintRef.current = paint;
  });

  // 高さが変わったら描き直す。
  useLayoutEffect(() => {
    heightRef.current = height;
    paintRef.current(true);
  }, [height]);

  useEffect(() => {
    const flushMeter = () => {
      meterRafRef.current = null;
      if (!pendingRef.current) return;
      pendingRef.current = false;
      paintRef.current(false);
    };

    const id = juceBridge.addEventListener('meterUpdate', (d: unknown) => {
      const m = d as MeterUpdateData;
      levelsRef.current = {
        left: m.output?.peakLeft ?? -60,
        right: m.output?.peakRight ?? -60,
      };
      pendingRef.current = true;
      if (meterRafRef.current === null)
        meterRafRef.current = requestAnimationFrame(flushMeter);
    });
    return () => {
      juceBridge.removeEventListener(id);
      if (meterRafRef.current !== null)
        cancelAnimationFrame(meterRafRef.current);
      meterRafRef.current = null;
      pendingRef.current = false;
    };
  }, []);

  const scaleRef = useRef<HTMLCanvasElement | null>(null);
  useEffect(() => {
    const canvas = scaleRef.current;
    if (!canvas) return;
    const dpr = Math.max(1, window.devicePixelRatio || 1);
    const w = 22;
    const h = height;
    canvas.style.width = `${w}px`;
    canvas.style.height = `${h}px`;
    canvas.width = Math.round(w * dpr);
    canvas.height = Math.round(h * dpr);
    const ctx = canvas.getContext('2d');
    if (!ctx) return;
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, w, h);

    const dbToY = (db: number) => h - ((Math.max(MIN_DB, Math.min(0, db)) - MIN_DB) / (0 - MIN_DB)) * h;
    ctx.font = '10px "Red Hat Mono", monospace';
    ctx.fillStyle = '#e0e0e0';
    ctx.textAlign = 'left';
    ctx.textBaseline = 'middle';
    [0, -3, -6, -9, -12, -18, -24].forEach((db) => {
      const y = dbToY(db);
      // 上/下端に張り付くラベルはキャンバス内へ押し込む
      const yClamped = db === 0 ? 6 : Math.min(h - 6, y);
      ctx.fillText(db === 0 ? '0' : `${db}`, 2, yClamped);
    });
  }, [height]);

  return (
    <Box sx={{ display: 'flex', justifyContent: 'center', alignItems: 'flex-start', gap: 0.5, minHeight: 0 }}>
      <canvas ref={leftRef} style={{ borderRadius: 2, border: '1px solid #333', width: BAR_W, height }} />
      <canvas ref={rightRef} style={{ borderRadius: 2, border: '1px solid #333', width: BAR_W, height }} />
      <canvas ref={scaleRef} style={{ display: 'block' }} />
    </Box>
  );
}
