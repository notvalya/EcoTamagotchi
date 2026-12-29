import csv
import io
import json
import os
import sqlite3
import threading
import time
from datetime import datetime, timedelta
from urllib.request import urlopen
from urllib.error import URLError, HTTPError

from flask import Flask, Response, jsonify, render_template_string, request

PLANT_URL = os.environ.get("PLANT_URL", "http://YOUR_PLANT_NODE_IP/data")
POLL_SECONDS = int(os.environ.get("POLL_SECONDS", "10"))
DB_PATH = os.environ.get("DB_PATH", os.path.join(os.path.dirname(__file__), "plant_history.db"))

app = Flask(__name__)
collector_state = {"last_error": None, "last_attempt": None}
state_lock = threading.Lock()
collector_started = False
collector_start_lock = threading.Lock()

PAGE = r"""
<!doctype html>
<html lang="ru">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>EcoTamagotchi — история растения</title>
  <script src="https://cdn.jsdelivr.net/npm/chart.js"></script>
  <style>
    :root { color-scheme: light; --bg:#f4f7f3; --card:#fff; --ink:#23332b; --muted:#68776e; --green:#43845b; }
    * { box-sizing:border-box; }
    body { margin:0; padding:24px; background:var(--bg); color:var(--ink); font:16px/1.5 system-ui, sans-serif; }
    main { max-width:1100px; margin:auto; }
    h1 { margin:0 0 4px; font-size:clamp(24px,4vw,34px); }
    .sub, .muted { color:var(--muted); }
    .top { display:flex; flex-wrap:wrap; justify-content:space-between; align-items:center; gap:12px; margin-bottom:22px; }
    .status { background:#e6efe7; border-radius:999px; padding:7px 12px; font-size:14px; }
    .cards { display:grid; grid-template-columns:repeat(auto-fit,minmax(210px,1fr)); gap:14px; margin:18px 0; }
    .card, .chart-card { background:var(--card); border-radius:16px; padding:20px; box-shadow:0 2px 12px #2030200c; }
    .metric { font-size:36px; font-weight:700; margin:6px 0 0; }
    .unit { font-size:16px; color:var(--muted); font-weight:500; }
    .toolbar { display:flex; flex-wrap:wrap; gap:10px; align-items:center; margin:20px 0 14px; }
    select, a.button { border:1px solid #d5dfd6; border-radius:10px; padding:9px 12px; background:white; color:var(--ink); font:inherit; text-decoration:none; }
    .charts { display:grid; grid-template-columns:1fr; gap:14px; }
    .chart-card { min-height:300px; }
    .chart-card h2 { font-size:18px; margin:0 0 14px; }
    .chart-wrap { height:235px; }
    .foot { margin-top:18px; font-size:13px; color:var(--muted); overflow-wrap:anywhere; }
    .error { color:#a33b32; }
    @media(min-width:800px) { .charts { grid-template-columns:1fr 1fr; } }
  </style>
</head>
<body>
<main>
  <div class="top">
    <div>
      <h1>🌱 EcoTamagotchi</h1>
      <div class="sub">История состояния растения</div>
    </div>
    <div class="status" id="status">Подключение…</div>
  </div>

  <section class="cards">
    <div class="card">
      <div class="muted">Влажность почвы</div>
      <div class="metric" id="soil">— <span class="unit">%</span></div>
    </div>
    <div class="card">
      <div class="muted">Освещённость</div>
      <div class="metric" id="light">— <span class="unit">лк</span></div>
    </div>
    <div class="card">
      <div class="muted">Последняя запись</div>
      <div style="font-size:18px;font-weight:650;margin-top:12px" id="last-time">—</div>
      <div class="muted" style="font-size:13px" id="record-count">Записей: —</div>
    </div>
  </section>

  <div class="toolbar">
    <label for="period">Период:</label>
    <select id="period">
      <option value="hour">Последний час</option>
      <option value="day" selected>Последние сутки</option>
      <option value="week">Последняя неделя</option>
      <option value="month">Последний месяц</option>
      <option value="all">Вся история</option>
    </select>
    <a class="button" href="/export.csv">Скачать CSV</a>
  </div>

  <section class="charts">
    <div class="chart-card">
      <h2>Влажность почвы, %</h2>
      <div class="chart-wrap"><canvas id="soilChart"></canvas></div>
    </div>
    <div class="chart-card">
      <h2>Освещённость, лк</h2>
      <div class="chart-wrap"><canvas id="lightChart"></canvas></div>
    </div>
  </section>

  <div class="foot">
    Источник: <span id="source"></span> · Опрос каждые {{ poll_seconds }} сек.
    <div id="error" class="error"></div>
  </div>
</main>
<script>
let soilChart, lightChart;
const periodSelect = document.getElementById('period');
document.getElementById('source').textContent = {{ plant_url|tojson }};

function makeChart(canvasId, label, color, values) {
  return new Chart(document.getElementById(canvasId), {
    type: 'line',
    data: { labels: values.labels, datasets: [{
      label, data: values.data, borderColor: color, backgroundColor: color + '22',
      fill: true, tension: 0.25, pointRadius: values.data.length > 150 ? 0 : 2,
      borderWidth: 2
    }]},
    options: {
      responsive:true, maintainAspectRatio:false, animation:false,
      interaction:{intersect:false,mode:'index'},
      scales:{x:{ticks:{maxTicksLimit:8}},y:{beginAtZero:true}},
      plugins:{legend:{display:false}}
    }
  });
}

async function refreshLatest() {
  const r = await fetch('/api/latest');
  const d = await r.json();
  if (d.latest) {
    document.getElementById('soil').innerHTML = `${d.latest.soil.toFixed(1)} <span class="unit">%</span>`;
    document.getElementById('light').innerHTML = `${d.latest.light.toFixed(1)} <span class="unit">лк</span>`;
    document.getElementById('last-time').textContent = new Date(d.latest.timestamp).toLocaleString();
  }
  document.getElementById('record-count').textContent = 'Записей в базе: ' + d.count;
  const status = document.getElementById('status');
  status.textContent = d.last_error ? 'Нет связи с ESP32' : 'Сбор данных работает';
  status.style.background = d.last_error ? '#f8e6e3' : '#e6efe7';
  document.getElementById('error').textContent = d.last_error ? ('Последняя ошибка: ' + d.last_error) : '';
}

async function refreshCharts() {
  const r = await fetch('/api/history?period=' + periodSelect.value);
  const d = await r.json();
  const values = {
    labels: d.records.map(x => new Date(x.timestamp).toLocaleString()),
    data: d.records.map(x => x.soil)
  };
  const lights = {labels: values.labels, data: d.records.map(x => x.light)};
  if (soilChart) soilChart.destroy();
  if (lightChart) lightChart.destroy();
  soilChart = makeChart('soilChart', 'Влажность', '#43845b', values);
  lightChart = makeChart('lightChart', 'Освещённость', '#d39a32', lights);
}
periodSelect.addEventListener('change', refreshCharts);
async function refreshAll() {
  try { await refreshLatest(); await refreshCharts(); }
  catch(e) { document.getElementById('status').textContent = 'Ошибка загрузки страницы'; }
}
refreshAll();
setInterval(refreshLatest, 5000);
setInterval(refreshCharts, 30000);
</script>
</body>
</html>
"""

def db_connect():
    conn = sqlite3.connect(DB_PATH, timeout=15)
    conn.row_factory = sqlite3.Row
    return conn

def init_db():
    with db_connect() as conn:
        conn.execute("""
            CREATE TABLE IF NOT EXISTS measurements (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                timestamp TEXT NOT NULL,
                soil REAL NOT NULL,
                light REAL NOT NULL
            )
        """)
        conn.execute("CREATE INDEX IF NOT EXISTS idx_measurements_timestamp ON measurements(timestamp)")

def fetch_plant_data():
    with urlopen(PLANT_URL, timeout=5) as response:
        payload = json.loads(response.read().decode("utf-8"))
    if "soil" not in payload or "light" not in payload:
        raise ValueError("В JSON ESP32 должны присутствовать поля soil и light")
    soil = float(payload["soil"])
    light = float(payload["light"])
    if not (0 <= soil <= 1000 and 0 <= light <= 1_000_000):
        raise ValueError("Получены неправдоподобные значения датчиков")
    return soil, light

def collector_loop():
    while True:
        attempt = datetime.now().astimezone().isoformat(timespec="seconds")
        try:
            soil, light = fetch_plant_data()
            with db_connect() as conn:
                conn.execute(
                    "INSERT INTO measurements(timestamp, soil, light) VALUES (?, ?, ?)",
                    (attempt, soil, light)
                )
            with state_lock:
                collector_state["last_error"] = None
                collector_state["last_attempt"] = attempt
        except Exception as exc:
            with state_lock:
                collector_state["last_error"] = str(exc)
                collector_state["last_attempt"] = attempt
        time.sleep(max(2, POLL_SECONDS))

def start_collector():
    global collector_started
    with collector_start_lock:
        if not collector_started:
            thread = threading.Thread(target=collector_loop, name="plant-data-collector", daemon=True)
            thread.start()
            collector_started = True

@app.route("/")
def index():
    return render_template_string(PAGE, plant_url=PLANT_URL, poll_seconds=POLL_SECONDS)

@app.route("/api/latest")
def latest():
    with db_connect() as conn:
        row = conn.execute(
            "SELECT timestamp, soil, light FROM measurements ORDER BY id DESC LIMIT 1"
        ).fetchone()
        count = conn.execute("SELECT COUNT(*) FROM measurements").fetchone()[0]
    with state_lock:
        error = collector_state["last_error"]
    return jsonify({"latest": dict(row) if row else None, "count": count, "last_error": error})

@app.route("/api/history")
def history():
    period = request.args.get("period", "day")
    durations = {
        "hour": timedelta(hours=1),
        "day": timedelta(days=1),
        "week": timedelta(days=7),
        "month": timedelta(days=30),
    }
    if period == "all":
        query = "SELECT timestamp, soil, light FROM measurements ORDER BY id"
        params = ()
    else:
        delta = durations.get(period, timedelta(days=1))
        cutoff = (datetime.now().astimezone() - delta).isoformat(timespec="seconds")
        query = "SELECT timestamp, soil, light FROM measurements WHERE timestamp >= ? ORDER BY id"
        params = (cutoff,)
    with db_connect() as conn:
        rows = conn.execute(query, params).fetchall()
    return jsonify({"records": [dict(row) for row in rows]})

@app.route("/export.csv")
def export_csv():
    with db_connect() as conn:
        rows = conn.execute(
            "SELECT timestamp, soil, light FROM measurements ORDER BY id"
        ).fetchall()
    output = io.StringIO()
    writer = csv.writer(output)
    writer.writerow(["timestamp", "soil_percent", "light_lux"])
    for row in rows:
        writer.writerow([row["timestamp"], row["soil"], row["light"]])
    return Response(
        "\ufeff" + output.getvalue(),
        mimetype="text/csv; charset=utf-8",
        headers={"Content-Disposition": "attachment; filename=plant_history.csv"}
    )

if __name__ == "__main__":
    init_db()
    start_collector()
    print("EcoTamagotchi history server")
    print(f"ESP32 endpoint: {PLANT_URL}")
    print(f"Database: {DB_PATH}")
    print(f"Polling interval: {POLL_SECONDS} seconds")
    print("Open http://127.0.0.1:5000 in your browser")
    app.run(host="127.0.0.1", port=5000, debug=False, use_reloader=False)
