import 'dotenv/config';
import mqtt from 'mqtt';
import mysql from 'mysql2/promise';
import express from 'express';
import cors from 'cors';

const db = mysql.createPool({
  host: process.env.DB_HOST,
  port: Number(process.env.DB_PORT || 4000),
  user: process.env.DB_USER,
  password: process.env.DB_PASS,
  database: process.env.DB_NAME || 'sobatlele',
  ssl: { minVersion: 'TLSv1.2', rejectUnauthorized: true },
  connectionLimit: 3,
  enableKeepAlive: true,
});

// Uji koneksi database saat startup
try {
  const conn = await db.getConnection();
  console.log('[DB] Terhubung ke TiDB/MySQL');
  conn.release();
} catch (err) {
  console.error('[DB] Gagal terhubung:', err.message);
}

// Subscriber MQTT
const mqttUrl = process.env.MQTT_URL || 'mqtt://broker.hivemq.com:1883';
const client = mqtt.connect(mqttUrl, {
  clientId: 'lele-server-' + Math.random().toString(16).slice(2, 8),
});

client.on('connect', () => {
  console.log('[MQTT] Terhubung ke', mqttUrl);
  client.subscribe('unsika/lele/+/data', (err) => {
    if (err) console.error('[MQTT] Gagal subscribe:', err.message);
    else console.log('[MQTT] Subscribe: unsika/lele/+/data');
  });
});

client.on('error', (err) => {
  console.error('[MQTT] Error:', err.message);
});

// Konfigurasi OpenWA (opsional, aktif jika WA_API_URL & WA_TARGET diisi)
const WA_API_URL = process.env.WA_API_URL || '';
const WA_API_KEY = process.env.WA_API_KEY || '';
const WA_TARGET = process.env.WA_TARGET || '';
const WA_COOLDOWN_MS = Number(process.env.WA_COOLDOWN_MINUTES || 15) * 60 * 1000;
const lastWaSent = new Map();

function buildRecommendations(d) {
  const recs = [];
  if (typeof d.jernih === 'number' && d.jernih < 50) {
    recs.push(`Kejernihan rendah (${d.jernih}%): disarankan ganti air 20-30% & kurangi pakan sementara.`);
  }
  if (typeof d.ph === 'number' && (d.ph < 6.5 || d.ph > 8.5)) {
    recs.push(`pH tidak normal (${d.ph}): cek kualitas air & lakukan pergantian air bertahap.`);
  }
  if (typeof d.suhu === 'number' && (d.suhu < 25 || d.suhu > 30)) {
    recs.push(`Suhu di luar rentang ideal (${d.suhu}°C): periksa aerasi/peneduh kolam.`);
  }
  return recs;
}

async function maybeSendWhatsApp(d) {
  if (!WA_API_URL || !WA_TARGET) return;
  const recs = buildRecommendations(d);
  if (!recs.length) return;

  const kolam = d.id || 'kolam1';
  const now = Date.now();
  if (now - (lastWaSent.get(kolam) || 0) < WA_COOLDOWN_MS) return;

  const to = WA_TARGET.includes('@') ? WA_TARGET : `${WA_TARGET}@c.us`;
  const message =
    `*[SobatLele - Peringatan ${kolam}]*\n\n` +
    `Status: ${d.status || 'WASPADA/BAHAYA'}\n` +
    `Suhu  : ${d.suhu ?? '-'}°C\n` +
    `pH     : ${d.ph ?? '-'}\n` +
    `Jernih : ${d.jernih ?? '-'}%\n\n` +
    `Rekomendasi:\n- ${recs.join('\n- ')}`;

  const headers = { 'Content-Type': 'application/json' };
  if (WA_API_KEY) headers['X-API-Key'] = WA_API_KEY;

  try {
    const res = await fetch(WA_API_URL, {
      method: 'POST',
      headers,
      body: JSON.stringify({ chatId: to, text: message }),
    });
    if (res.ok) {
      lastWaSent.set(kolam, now);
      console.log(`[OpenWA] Notifikasi terkirim untuk ${kolam}`);
    } else {
      console.error(`[OpenWA] Gagal kirim (${res.status})`);
    }
  } catch (err) {
    console.error('[OpenWA] Error:', err.message);
  }
}

client.on('message', async (_topic, buf) => {
  try {
    const d = JSON.parse(buf.toString());
    await db.execute(
      `INSERT INTO pembacaan (kolam_id, seq, suhu, ph, jernih, level_cm, status, rssi)
       VALUES (?, ?, ?, ?, ?, ?, ?, ?)`,
      [
        d.id || 'kolam1',
        d.seq ?? null,
        d.suhu ?? null,
        d.ph ?? null,
        d.jernih ?? null,
        d.level_cm ?? null,
        d.status ?? null,
        d.rssi ?? null,
      ]
    );
    await maybeSendWhatsApp(d);
  } catch (err) {
    console.error('[MQTT->DB] Gagal simpan:', err.message);
  }
});

// Express API
const app = express();
app.use(cors());

app.get('/', (_req, res) => {
  res.json({
    service: 'SobatLele API',
    status: 'ok',
    endpoints: ['/health', '/api/pembacaan', '/api/pembacaan/csv'],
  });
});

app.get('/health', (_req, res) => {
  res.json({ status: 'ok', uptime: Math.floor(process.uptime()) });
});

app.get('/api/pembacaan', async (req, res) => {
  try {
    const kolam = req.query.kolam || 'kolam1';
    const limit = Math.min(Math.max(Number(req.query.limit) || 200, 1), 5000);
    const [rows] = await db.execute(
      `SELECT id, kolam_id, waktu, seq, suhu, ph, jernih, level_cm, status, rssi
       FROM pembacaan
       WHERE kolam_id = ?
       ORDER BY waktu DESC
       LIMIT ${limit}`,
      [kolam]
    );
    res.json(rows);
  } catch (err) {
    console.error('[API] /api/pembacaan error:', err.message);
    res.status(500).json({ error: 'Gagal mengambil data pembacaan' });
  }
});

app.get('/api/pembacaan/csv', async (req, res) => {
  try {
    const kolam = req.query.kolam || 'kolam1';
    const limit = Math.min(Math.max(Number(req.query.limit) || 5000, 1), 20000);
    const [rows] = await db.execute(
      `SELECT id, kolam_id, waktu, seq, suhu, ph, jernih, level_cm, status, rssi
       FROM pembacaan
       WHERE kolam_id = ?
       ORDER BY waktu DESC
       LIMIT ${limit}`,
      [kolam]
    );

    const header = 'id,kolam_id,waktu,seq,suhu,ph,jernih,level_cm,status,rssi';
    const lines = rows.map((r) =>
      [
        r.id,
        r.kolam_id,
        r.waktu instanceof Date ? r.waktu.toISOString() : r.waktu,
        r.seq ?? '',
        r.suhu ?? '',
        r.ph ?? '',
        r.jernih ?? '',
        r.level_cm ?? '',
        r.status ?? '',
        r.rssi ?? '',
      ].join(',')
    );

    res.setHeader('Content-Type', 'text/csv; charset=utf-8');
    res.setHeader('Content-Disposition', `attachment; filename="pembacaan-${kolam}.csv"`);
    res.send([header, ...lines].join('\n'));
  } catch (err) {
    console.error('[API] /api/pembacaan/csv error:', err.message);
    res.status(500).json({ error: 'Gagal mengekspor CSV' });
  }
});

const port = Number(process.env.PORT || 3000);
app.listen(port, () => {
  console.log(`[API] Server berjalan di port ${port}`);
});
