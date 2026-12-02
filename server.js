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
       LIMIT ?`,
      [kolam, String(limit)]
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
       LIMIT ?`,
      [kolam, String(limit)]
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
