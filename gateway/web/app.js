/* 智慧寝室监控面板 - 原生 JS，无外部依赖 */
(function () {
    "use strict";

    const state = {
        devices: [],
        events: [],
        settings: null,
        selectedId: null,
        readings: [],
        loading: false,
        firstLoad: true
    };

    const ALARM_LABELS = {
        temp_high: "温度过高",
        temp_low: "温度过低",
        hum_high: "湿度过高",
        hum_low: "湿度过低"
    };

    const $ = (sel) => document.querySelector(sel);

    function escapeHtml(value) {
        return String(value == null ? "" : value)
            .replace(/&/g, "&amp;")
            .replace(/</g, "&lt;")
            .replace(/>/g, "&gt;")
            .replace(/"/g, "&quot;")
            .replace(/'/g, "&#39;");
    }

    function pad(n) {
        return n < 10 ? "0" + n : String(n);
    }

    function fmtTime(ts) {
        if (!ts) return "--";
        const d = new Date(ts * 1000);
        return pad(d.getHours()) + ":" + pad(d.getMinutes()) + ":" + pad(d.getSeconds());
    }

    function fmtShort(ts) {
        const d = new Date(ts * 1000);
        return pad(d.getHours()) + ":" + pad(d.getMinutes());
    }

    function ago(ts) {
        if (!ts) return "从未上报";
        const sec = Math.max(0, Math.floor(Date.now() / 1000 - ts));
        if (sec < 10) return "刚刚";
        if (sec < 60) return sec + " 秒前";
        if (sec < 3600) return Math.floor(sec / 60) + " 分钟前";
        return Math.floor(sec / 3600) + " 小时前";
    }

    let toastTimer = null;
    function showToast(message, isError) {
        const el = $("#toast");
        el.textContent = message;
        el.className = "toast show" + (isError ? " error" : "");
        clearTimeout(toastTimer);
        toastTimer = setTimeout(() => {
            el.className = "toast" + (isError ? " error" : "");
        }, 2600);
    }

    async function api(path, options) {
        const opt = Object.assign({}, options || {});
        if (opt.body && typeof opt.body !== "string") {
            opt.body = JSON.stringify(opt.body);
            opt.headers = Object.assign({ "Content-Type": "application/json" }, opt.headers || {});
        }
        const resp = await fetch(path, opt);
        const text = await resp.text();
        let data = null;
        try {
            data = text ? JSON.parse(text) : null;
        } catch (e) {
            data = null;
        }
        if (!resp.ok) {
            throw new Error((data && data.error) || ("请求失败 (" + resp.status + ")"));
        }
        return data;
    }

    function deviceName(id) {
        const d = state.devices.find((x) => x.id === id);
        return d ? d.name : ("节点 " + id);
    }

    function setConnection(online) {
        const dot = $("#connDot");
        const text = $("#connText");
        dot.className = "dot " + (online ? "online" : "offline");
        text.textContent = online ? "网关在线" : "连接失败";
    }

    function renderStats() {
        const online = state.devices.filter((d) => d.online);
        const withData = online.filter((d) => d.has_data);

        $("#statOnline").textContent = String(online.length);
        $("#statTotal").textContent = "共 " + state.devices.length + " 个";

        if (withData.length) {
            const avgTemp = withData.reduce((s, d) => s + d.temp, 0) / withData.length;
            const avgHum = withData.reduce((s, d) => s + d.hum, 0) / withData.length;
            $("#statTemp").textContent = avgTemp.toFixed(1) + " °C";
            $("#statHum").textContent = avgHum.toFixed(1) + " %";
        } else {
            $("#statTemp").textContent = "-";
            $("#statHum").textContent = "-";
        }

        const alarmNodes = state.devices.filter((d) => d.alarms && d.alarms.length).length;
        $("#statAlarms").textContent = String(alarmNodes);
    }

    function renderDevices() {
        const grid = $("#deviceGrid");

        if (!state.devices.length) {
            grid.innerHTML = '<div class="empty">暂无节点。请点击“立即发现”，或检查节点是否已上电。</div>';
            return;
        }

        grid.innerHTML = state.devices.map((d) => {
            const alarms = d.alarms || [];
            const alarmChips = alarms.map((a) =>
                '<span class="chip">' + escapeHtml(ALARM_LABELS[a] || a) + "</span>"
            ).join("");
            const temp = d.has_data ? d.temp.toFixed(1) : "--";
            const hum = d.has_data ? d.hum.toFixed(1) : "--";
            const cardClass = [
                "device-card",
                d.online ? "" : "is-offline",
                alarms.length ? "alarm" : "",
                state.selectedId === d.id ? "selected" : ""
            ].join(" ").trim();

            return (
                '<article class="' + cardClass + '" data-id="' + d.id + '">' +
                    '<div class="device-top">' +
                        '<span class="device-name" data-rename="' + d.id + '" title="双击重命名">' +
                            escapeHtml(d.name) +
                        "</span>" +
                        '<span class="badge ' + (d.online ? "online" : "offline") + '">' +
                            (d.online ? "在线" : "离线") +
                        "</span>" +
                    "</div>" +
                    '<div class="readings">' +
                        '<div class="reading temp"><span class="value">' + temp + '</span><span class="unit">°C</span></div>' +
                        '<div class="reading hum"><span class="value">' + hum + '</span><span class="unit">%RH</span></div>' +
                    "</div>" +
                    '<div class="alarm-chips">' + alarmChips + "</div>" +
                    '<div class="meta">' +
                        "IP：" + escapeHtml(d.ip || "-") + "<br>" +
                        "MAC：" + escapeHtml(d.mac || "-") + "<br>" +
                        "最后上报：" + ago(d.last_seen) +
                    "</div>" +
                    '<div class="actions">' +
                        '<button class="btn ' + (d.relay ? "on" : "") + '" data-act="fan" data-id="' + d.id + '">' +
                            "风扇 " + (d.relay ? "开" : "关") +
                        "</button>" +
                        '<button class="btn ' + (d.led ? "on" : "") + '" data-act="light" data-id="' + d.id + '">' +
                            "照明 " + (d.led ? "开" : "关") +
                        "</button>" +
                        '<button class="btn" data-chart="' + d.id + '">查看曲线</button>' +
                    "</div>" +
                "</article>"
            );
        }).join("");
    }

    function renderEvents() {
        const list = $("#eventList");
        $("#eventCount").textContent = state.events.length + " 条";

        if (!state.events.length) {
            list.innerHTML = '<li class="empty">暂无事件</li>';
            return;
        }

        list.innerHTML = state.events.map((e) => {
            let cls = "alert";
            if (e.kind === "offline") cls = "offline";
            else if (e.kind.indexOf("recover") === 0) cls = "recover";

            return (
                '<li class="' + cls + '">' +
                    '<div class="event-head">' +
                        "<span>" + escapeHtml(deviceName(e.device_id)) + "</span>" +
                        "<span>" + fmtTime(e.ts) + " · " + ago(e.ts) + "</span>" +
                    "</div>" +
                    '<div class="event-msg">' + escapeHtml(e.message) + "</div>" +
                "</li>"
            );
        }).join("");
    }

    function setSettingsForm(settings) {
        if (!settings) return;
        const active = document.activeElement;
        const map = {
            tempHigh: settings.temp_high,
            tempLow: settings.temp_low,
            humHigh: settings.hum_high,
            humLow: settings.hum_low
        };
        Object.keys(map).forEach((id) => {
            const el = document.getElementById(id);
            if (el && el !== active)
                el.value = Number(map[id]).toFixed(1);
        });
    }

    function renderChart() {
        const canvas = $("#chart");
        const empty = $("#chartEmpty");
        const readings = state.readings;
        const selected = state.devices.find((d) => d.id === state.selectedId);

        $("#chartTitle").textContent = selected ? selected.name : "未选择节点";

        if (!readings || readings.length < 2) {
            empty.style.display = "block";
            empty.textContent = selected
                ? "该节点数据不足，等待下一次上报..."
                : "点击节点卡片上的“查看曲线”显示最近 10 分钟数据";
            const ctx = canvas.getContext("2d");
            ctx.setTransform(1, 0, 0, 1, 0, 0);
            ctx.clearRect(0, 0, canvas.width, canvas.height);
            return;
        }
        empty.style.display = "none";

        const dpr = window.devicePixelRatio || 1;
        const rect = canvas.getBoundingClientRect();
        const width = Math.max(320, rect.width);
        const height = 280;

        canvas.width = Math.round(width * dpr);
        canvas.height = Math.round(height * dpr);
        const ctx = canvas.getContext("2d");
        ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
        ctx.clearRect(0, 0, width, height);

        const padL = 46;
        const padR = 46;
        const padT = 16;
        const padB = 30;
        const plotW = width - padL - padR;
        const plotH = height - padT - padB;

        const temps = readings.map((r) => r.temp);
        const hums = readings.map((r) => r.hum);
        let tMin = Math.min.apply(null, temps);
        let tMax = Math.max.apply(null, temps);
        if (tMax - tMin < 2) {
            tMin -= 1;
            tMax += 1;
        } else {
            tMin -= 1;
            tMax += 1;
        }

        const n = readings.length;
        const xAt = (i) => padL + (plotW * i) / (n - 1);
        const yTemp = (v) => padT + plotH * (1 - (v - tMin) / (tMax - tMin));
        const yHum = (v) => padT + plotH * (1 - v / 100);

        // 网格与坐标
        ctx.strokeStyle = "#eef1f6";
        ctx.fillStyle = "#7b8aa0";
        ctx.font = "11px 'Microsoft YaHei', sans-serif";
        ctx.lineWidth = 1;
        for (let i = 0; i <= 4; i++) {
            const y = padT + (plotH * i) / 4;
            ctx.beginPath();
            ctx.moveTo(padL, y);
            ctx.lineTo(width - padR, y);
            ctx.stroke();

            const tv = tMax - ((tMax - tMin) * i) / 4;
            ctx.textAlign = "right";
            ctx.fillText(tv.toFixed(1) + "°", padL - 8, y + 4);

            const hv = 100 - (100 * i) / 4;
            ctx.textAlign = "left";
            ctx.fillStyle = "#3f9f90";
            ctx.fillText(hv.toFixed(0) + "%", width - padR + 8, y + 4);
            ctx.fillStyle = "#7b8aa0";
        }

        // X 轴时间
        const labelCount = Math.min(4, n);
        ctx.textAlign = "center";
        for (let i = 0; i < labelCount; i++) {
            const idx = Math.round(((n - 1) * i) / Math.max(1, labelCount - 1));
            ctx.fillText(fmtShort(readings[idx].ts), xAt(idx), height - 9);
        }

        function drawLine(values, yFn, color, fill) {
            ctx.beginPath();
            values.forEach((v, i) => {
                const x = xAt(i);
                const y = yFn(v);
                if (i === 0) ctx.moveTo(x, y);
                else ctx.lineTo(x, y);
            });
            ctx.strokeStyle = color;
            ctx.lineWidth = 2;
            ctx.lineJoin = "round";
            ctx.stroke();

            if (fill) {
                ctx.lineTo(xAt(n - 1), padT + plotH);
                ctx.lineTo(xAt(0), padT + plotH);
                ctx.closePath();
                const grad = ctx.createLinearGradient(0, padT, 0, padT + plotH);
                grad.addColorStop(0, fill);
                grad.addColorStop(1, "rgba(47,111,235,0)");
                ctx.fillStyle = grad;
                ctx.fill();
            }
        }

        drawLine(temps, yTemp, "#2f6feb", "rgba(47,111,235,0.10)");
        drawLine(hums, yHum, "#0e9f8a", null);

        // 最新点
        const lastIdx = n - 1;
        [
            { y: yTemp(temps[lastIdx]), color: "#2f6feb" },
            { y: yHum(hums[lastIdx]), color: "#0e9f8a" }
        ].forEach((p) => {
            ctx.beginPath();
            ctx.arc(xAt(lastIdx), p.y, 3.5, 0, Math.PI * 2);
            ctx.fillStyle = p.color;
            ctx.fill();
            ctx.strokeStyle = "#fff";
            ctx.lineWidth = 1.5;
            ctx.stroke();
        });
    }

    async function loadReadings() {
        if (!state.selectedId) {
            state.readings = [];
            renderChart();
            return;
        }
        try {
            const data = await api("/api/readings?id=" + state.selectedId + "&limit=120");
            state.readings = data.readings || [];
        } catch (e) {
            state.readings = [];
        }
        renderChart();
    }

    async function loadAll() {
        if (state.loading) return;
        state.loading = true;
        try {
            const [devices, events, settings] = await Promise.all([
                api("/api/devices"),
                api("/api/events?limit=30"),
                api("/api/settings")
            ]);

            state.devices = devices.devices || [];
            state.events = events.events || [];
            state.settings = settings;

            if (state.firstLoad) {
                const candidate = state.devices.find((d) => d.online) || state.devices[0];
                if (candidate) state.selectedId = candidate.id;
                setSettingsForm(settings);
                state.firstLoad = false;
            } else {
                setSettingsForm(settings);
            }

            renderStats();
            renderDevices();
            renderEvents();
            setConnection(true);
            $("#lastUpdate").textContent = "最后更新 " + fmtTime(Date.now() / 1000);

            await loadReadings();
        } catch (e) {
            setConnection(false);
        } finally {
            state.loading = false;
        }
    }

    async function toggleControl(id, actuator) {
        const device = state.devices.find((d) => d.id === id);
        if (!device) return;
        if (!device.online) {
            showToast("节点离线，无法控制", true);
            return;
        }
        const current = actuator === "fan" ? device.relay : device.led;
        const value = current ? 0 : 1;

        try {
            await api("/api/control", {
                method: "POST",
                body: { id: id, actuator: actuator, value: value }
            });
            showToast((actuator === "fan" ? "风扇" : "照明") + (value ? "已打开" : "已关闭"));
            await loadAll();
        } catch (e) {
            showToast(e.message, true);
        }
    }

    async function renameDevice(id) {
        const device = state.devices.find((d) => d.id === id);
        if (!device) return;
        const name = window.prompt("输入新的节点名称", device.name);
        if (!name || !name.trim()) return;
        try {
            await api("/api/rename", {
                method: "POST",
                body: { id: id, name: name.trim() }
            });
            showToast("名称已更新");
            await loadAll();
        } catch (e) {
            showToast(e.message, true);
        }
    }

    function bindEvents() {
        $("#deviceGrid").addEventListener("click", (ev) => {
            const chartBtn = ev.target.closest("[data-chart]");
            if (chartBtn) {
                state.selectedId = Number(chartBtn.getAttribute("data-chart"));
                renderDevices();
                loadReadings();
                return;
            }
            const actBtn = ev.target.closest("[data-act]");
            if (actBtn) {
                toggleControl(Number(actBtn.getAttribute("data-id")), actBtn.getAttribute("data-act"));
            }
        });

        $("#deviceGrid").addEventListener("dblclick", (ev) => {
            const nameEl = ev.target.closest("[data-rename]");
            if (nameEl) renameDevice(Number(nameEl.getAttribute("data-rename")));
        });

        $("#btnDiscover").addEventListener("click", async () => {
            try {
                const data = await api("/api/discover", { method: "POST" });
                showToast("已向 " + data.sent + " 个广播地址发送发现请求");
            } catch (e) {
                showToast(e.message, true);
            }
        });

        $("#settingsForm").addEventListener("submit", async (ev) => {
            ev.preventDefault();
            const body = {
                temp_high: parseFloat($("#tempHigh").value),
                temp_low: parseFloat($("#tempLow").value),
                hum_high: parseFloat($("#humHigh").value),
                hum_low: parseFloat($("#humLow").value)
            };
            if (Object.values(body).some((v) => Number.isNaN(v))) {
                showToast("请输入有效数值", true);
                return;
            }
            if (body.temp_low >= body.temp_high || body.hum_low >= body.hum_high) {
                showToast("下限必须小于上限", true);
                return;
            }
            try {
                const settings = await api("/api/settings", { method: "POST", body: body });
                state.settings = settings;
                setSettingsForm(settings);
                showToast("阈值已保存并生效");
                await loadAll();
            } catch (e) {
                showToast(e.message, true);
            }
        });

        let resizeTimer = null;
        window.addEventListener("resize", () => {
            clearTimeout(resizeTimer);
            resizeTimer = setTimeout(renderChart, 160);
        });
    }

    function startClock() {
        function tick() {
            const d = new Date();
            $("#clock").textContent =
                pad(d.getHours()) + ":" + pad(d.getMinutes()) + ":" + pad(d.getSeconds());
        }
        tick();
        setInterval(tick, 1000);
    }

    bindEvents();
    startClock();
    loadAll();
    setInterval(loadAll, 3000);
})();
