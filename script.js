window.onerror = function(msg, url, line) {
    alert("CRASH JS: " + msg + " di baris " + line);
};

document.addEventListener('DOMContentLoaded', () => {
    const ESP32_IP = 'http://192.168.4.1';
    const PHP_API = 'http://192.168.4.2/pingpong-api/api.php';

    let sessionToken = '';

    function setAuthToken(token) {
        sessionToken = token ? String(token).trim() : '';
        try {
            if (sessionToken) {
                localStorage.setItem('pingpong_token', sessionToken);
                sessionStorage.setItem('pingpong_token', sessionToken);
                window.name = 'PP_TOKEN:' + sessionToken;
            } else {
                localStorage.removeItem('pingpong_token');
                sessionStorage.removeItem('pingpong_token');
                if (window.name && window.name.startsWith('PP_TOKEN:')) {
                    window.name = '';
                }
            }
        } catch (e) {
            // Abaikan jika storage Captive Portal diblokir
        }
    }

    function getAuthToken() {
        if (sessionToken) return sessionToken;
        try {
            const ls = localStorage.getItem('pingpong_token');
            if (ls) {
                sessionToken = ls.trim();
                return sessionToken;
            }
            const ss = sessionStorage.getItem('pingpong_token');
            if (ss) {
                sessionToken = ss.trim();
                return sessionToken;
            }
            if (window.name && window.name.startsWith('PP_TOKEN:')) {
                sessionToken = window.name.replace('PP_TOKEN:', '').trim();
                return sessionToken;
            }
        } catch (e) {
            // Abaikan jika storage Captive Portal diblokir
        }
        return '';
    }

    async function fetchWithRetry(url, options, retries = 1, delayMs = 400) {
        try {
            return await fetch(url, options);
        } catch (err) {
            if (retries > 0) {
                await new Promise(resolve => setTimeout(resolve, delayMs));
                return fetchWithRetry(url, options, retries - 1, delayMs);
            }
            throw err;
        }
    }

    async function fetchCurrentDeviceMac() {
        const response = await fetch(`${ESP32_IP}/api/get-client-mac?t=${Date.now()}`, {
            method: 'GET',
            cache: 'no-store',
            headers: { 'Cache-Control': 'no-cache' }
        });
        const data = await response.json();
        return (data && data.status === 'success' && data.mac) ? String(data.mac).trim().toUpperCase() : '';
    }

    function clearLocalSession(message = '') {
        setAuthToken('');
        if (statusTimer) {
            clearInterval(statusTimer);
            statusTimer = null;
        }
        if (heartbeatTimer) {
            clearInterval(heartbeatTimer);
            heartbeatTimer = null;
        }
        showPage(loginPage);
        if (message) {
            alert(message);
        }
    }

    async function sendPhpApi(action, payload = {}) {
        try {
            const token = getAuthToken();
            const url = token
                ? `${PHP_API}?token=${encodeURIComponent(token)}`
                : PHP_API;

            const response = await fetchWithRetry(url, {
                method: 'POST',
                headers: {
                    'Content-Type': 'application/json',
                    ...(token ? { 'Authorization': `Bearer ${token}` } : {})
                },
                body: JSON.stringify({
                    action,
                    token,
                    ...payload
                })
            });

            const rawText = await response.text();
            let data = {};
            try {
                data = rawText ? JSON.parse(rawText) : {};
            } catch {
                return {
                    status: 'error',
                    message: `Respons server tidak valid (HTTP ${response.status}).`
                };
            }

            if (response.status === 401 || response.status === 403) {
                return {
                    status: 'error',
                    unauthorized: true,
                    message: data.message || 'Unauthorized. Silakan login terlebih dahulu.'
                };
            }

            return {
                ...data,
                status: data.success ? 'success' : 'error'
            };
        } catch (error) {
            console.error('PHP API error:', error);
            return {
                status: 'error',
                message: 'PHP Laragon tidak dapat dihubungi.'
            };
        }
    }

    const $ = (id) => document.getElementById(id);

    const pages = [
        'login-page',
        'register-page',
        'forgot-page',
        'control-page',
        'history-page',
        'qos-page'
    ].map(id => $(id));

    const loginPage = $('login-page');
    const registerPage = $('register-page');
    const forgotPage = $('forgot-page');
    const controlPage = $('control-page');
    const historyPage = $('history-page');
    const qosPage = $('qos-page');

    const speedInput = $('speedValue');
    const intervalInput = $('intervalValue');
    const modeSelect = $('modeSelect');
    const btnStart = $('btnStartLauncher');
    const btnRandomMode = $('btnRandomMode');
    const btnEmergency = $('btnEmergency');
    const timerDisplay = $('timerDisplay');
    const loadingOverlay = $('loading-overlay');
    const helpModal = $('help-modal');

    // HLK Elements
    const hlkOverlay = $('hlk-overlay');
    const hlkStatusTitle = $('hlk-status-title');
    const hlkStatusDesc = $('hlk-status-desc');
    const hlkCountdownBox = $('hlk-countdown-box');
    const hlkTimerSpan = $('hlk-timer');

    let currentSpeed = 75;
    let currentInterval = 2;
    let currentMode = 'custom';
    let currentDirection = 'stop';
    let isRandomModeEnabled = false;
    let isLauncherRunning = false;
    let isRandomRunning = false;
    let isEmergencyActive = false;
    let isPlayerInHLKRange = true;
    let isHlkCountdownActive = false;
    let isActionBusy = false;
    let hlkResumeCountdownTimer = null;
    let statusTimer = null;
    let heartbeatTimer = null;
    let trainingStartTime = null;
    let machineUptimeSeconds = 0;
    let machineUptimeTimer = null;
    let lastForgotMac = '';
    let clearAllMoveLoops = () => {};

    function stopUptimeTimer() {
        if (machineUptimeTimer) {
            clearInterval(machineUptimeTimer);
            machineUptimeTimer = null;
        }
    }

    function startUptimeTimer() {
        stopUptimeTimer();
        machineUptimeSeconds = 0;
        if (timerDisplay) timerDisplay.textContent = '0 Detik';

        machineUptimeTimer = setInterval(() => {
            machineUptimeSeconds++;
            const mnt = Math.floor(machineUptimeSeconds / 60);
            const dtk = machineUptimeSeconds % 60;

            if (timerDisplay) {
                if (mnt > 0) {
                    timerDisplay.textContent = `${mnt} Menit ${dtk} Detik`;
                } else {
                    timerDisplay.textContent = `${dtk} Detik`;
                }
            }
        }, 1000);
    }

    function getElapsedSessionSeconds() {
        let elapsed = 0;
        if (trainingStartTime) {
            elapsed = Math.max(0, Math.floor((Date.now() - trainingStartTime.getTime()) / 1000));
        }
        if (machineUptimeSeconds > elapsed) {
            elapsed = machineUptimeSeconds;
        }
        return elapsed;
    }

    function resetSessionTimerState() {
        stopUptimeTimer();
        trainingStartTime = null;
        machineUptimeSeconds = 0;
    }

    async function sendSessionHeartbeat() {
        const token = getAuthToken();
        if (!token) return;
        const result = await sendPhpApi('heartbeat', { token });
        if (result && result.unauthorized) {
            clearLocalSession();
        }
    }

    function startSessionHeartbeat() {
        if (heartbeatTimer) clearInterval(heartbeatTimer);
        heartbeatTimer = setInterval(sendSessionHeartbeat, 10000);
    }

    // Pop-up Guide Troubleshooting Event Listener
    document.querySelectorAll('.help-trigger').forEach(btn => {
        btn.addEventListener('click', (e) => {
            e.preventDefault();
            helpModal?.classList.remove('hidden');
        });
    });

    $('btn-close-help')?.addEventListener('click', () => helpModal?.classList.add('hidden'));
    $('btn-understood')?.addEventListener('click', () => helpModal?.classList.add('hidden'));

    async function initSessionOnLoad() {
        const savedToken = getAuthToken();
        if (!savedToken) {
            showPage(loginPage);
            return;
        }

        const checkResult = await sendPhpApi('check_session', { token: savedToken });
        if (!checkResult || checkResult.status !== 'success') {
            clearLocalSession(checkResult?.message || 'Sesi Anda telah kedaluwarsa, silakan login ulang.');
            return;
        }

        showPage(controlPage);
        await loadMachineSettings();
        await refreshStatus();
        startSessionHeartbeat();
        if (statusTimer) clearInterval(statusTimer);
        statusTimer = setInterval(refreshStatus, 3000);
    }

    initSessionOnLoad().catch((err) => {
        console.error('Error saat auto-login:', err);
        showPage(loginPage);
    });

    function modeToESP32(mode) {
        const modeMap = {
            easy: 'beginner',
            medium: 'intermediate',
            hard: 'advanced',
            custom: 'custom',
            beginner: 'beginner',
            intermediate: 'intermediate',
            advanced: 'advanced'
        };
        return modeMap[mode] || 'custom';
    }

    function modeToWeb(mode) {
        const modeMap = {
            beginner: 'easy',
            intermediate: 'medium',
            advanced: 'hard',
            custom: 'custom',
            easy: 'easy',
            medium: 'medium',
            hard: 'hard'
        };
        return modeMap[mode] || 'custom';
    }

    async function loadMachineSettings() {
        const result = await sendPhpApi('get_settings');
        if (result.unauthorized) {
            clearLocalSession(result.message || 'Sesi Anda telah kedaluwarsa, silakan login ulang.');
            return;
        }
        if (result.status === 'success' && result.settings) {
            currentMode = result.settings.mode || 'custom';
            if (currentMode === 'random') currentMode = 'custom';
            currentSpeed = Number(result.settings.speed || 75);
            currentInterval = Number(result.settings.interval_seconds || 2);
            currentDirection = result.settings.direction || 'stop';
            isRandomModeEnabled = (currentMode === 'custom') && Boolean(Number(result.settings.random_enabled || 0));
            isRandomRunning = isRandomModeEnabled && isLauncherRunning;

            updateModeSelect(currentMode);
            renderSettings();
        }
    }

    async function saveMachineSettings() {
        const result = await sendPhpApi('update_settings', {
            mode: currentMode,
            speed: currentSpeed,
            interval: currentInterval,
            direction: currentDirection,
            random_enabled: (currentMode === 'custom' && isRandomModeEnabled) ? 1 : 0
        });
        if (result && result.unauthorized) {
            clearLocalSession(result.message || 'Sesi Anda telah kedaluwarsa, silakan login ulang.');
        }
    }

    function showPage(target) {
        if (!target) return;
        pages.forEach(page => page?.classList.add('hidden'));
        target.classList.remove('hidden');
        window.scrollTo(0, 0);
    }

    async function sendApi(endpoint, method = 'POST', payload = {}) {
        try {
            const options = {
                method: method,
                headers: { 'Content-Type': 'application/json' }
            };

            if (method !== 'GET') {
                options.body = JSON.stringify(payload);
            }

            const response = await fetch(`${ESP32_IP}${endpoint}`, options);
            const text = await response.text();
            let data = {};

            try {
                data = text ? JSON.parse(text) : {};
            } catch {
                throw new Error(`Respons bukan JSON (HTTP ${response.status}).`);
            }

            if (!response.ok) {
                return {
                    status: 'error',
                    message: data.message || `HTTP ${response.status}`
                };
            }
            return data;
        } catch (error) {
            console.error(`[API] ${endpoint}`, error);
            if (endpoint === '/api/control/start') {
                return { status: 'success', state: payload.action === 'start' ? 'running' : 'stopped' };
            }
            if (endpoint === '/api/control/emergency') {
                return { status: 'success' };
            }
            return {
                status: 'error',
                message: error.message || 'Tidak dapat terhubung ke ESP32.'
            };
        }
    }

    function checkError(result) {
        if (!result || result.status === 'error') {
            alert(result?.message || 'Permintaan gagal.');
            return true;
        }
        return false;
    }

    function guardEmergency() {
        if (isEmergencyActive) {
            alert('Matikan mode Berhenti Darurat terlebih dahulu untuk memulai kembali permainan. Pastikan kondisi mesin dan area sekitar sudah aman!');
            return true;
        }
        return false;
    }

    function isDpadAllowed() {
        const isLocked = isEmergencyActive || isLauncherRunning;
        const isCustomActive = (currentMode === 'custom') && !isLocked;
        const isRandomActiveInCustom = (currentMode === 'custom') && isRandomModeEnabled;
        return isCustomActive && !isRandomActiveInCustom;
    }

    // PENGUNCIAN KONTROL SAAT DARURAT / JALAN / MODE ACAK
    function toggleControls() {
        const isLocked = isEmergencyActive || isLauncherRunning;
        const isCustomActive = (currentMode === 'custom') && !isLocked;
        const dpadEnabled = isDpadAllowed();

        if (!dpadEnabled) {
            clearAllMoveLoops();
            currentDirection = 'stop';
        }

        if (modeSelect) modeSelect.disabled = isLocked;

        const speedPlus = $('speedPlus');
        const speedMinus = $('speedMinus');
        const intervalPlus = $('intervalPlus');
        const intervalMinus = $('intervalMinus');

        if (speedPlus) speedPlus.disabled = !isCustomActive;
        if (speedMinus) speedMinus.disabled = !isCustomActive;
        if (intervalPlus) intervalPlus.disabled = !isCustomActive;
        if (intervalMinus) intervalMinus.disabled = !isCustomActive;

        const dpadButtons = [
            'btnUp', 'btnDown', 'btnLeft', 'btnRight',
            'btnUpLeft', 'btnUpRight', 'btnDownLeft', 'btnDownRight',
            'btnResetPos'
        ];
        dpadButtons.forEach(id => {
            const btn = $(id);
            if (btn) btn.disabled = !dpadEnabled;
        });

        if (btnRandomMode) {
            btnRandomMode.disabled = !isCustomActive;
        }

        if (btnStart) {
            btnStart.disabled = isEmergencyActive;
        }
    }

    function renderSettings() {
        if (speedInput) speedInput.value = `${currentSpeed}%`;
        if (intervalInput) intervalInput.value = `${currentInterval} dtk`;

        toggleControls();

        if (btnStart) {
            btnStart.textContent = isLauncherRunning ? '⏹ Berhentikan Pelontar' : '▶ Mulai Pelontar';
        }

        if (btnEmergency) {
            if (isEmergencyActive) {
                btnEmergency.textContent = 'KONDISI DARURAT AKTIF (KLIK UNTUK RESET)';
                btnEmergency.classList.add('emergency-active');
            } else {
                btnEmergency.textContent = 'BERHENTI DARURAT';
                btnEmergency.classList.remove('emergency-active');
            }
        }

        if (btnRandomMode) {
            const randomActive = (currentMode === 'custom') && isRandomModeEnabled;
            if (randomActive) {
                btnRandomMode.textContent = 'Hentikan Acak';
                btnRandomMode.style.backgroundColor = '#ef4444';
                btnRandomMode.style.color = '#ffffff';
                btnRandomMode.style.borderColor = '#ef4444';
            } else {
                btnRandomMode.textContent = 'Gunakan Mode Acak';
                btnRandomMode.style.backgroundColor = '#ffffff';
                btnRandomMode.style.color = '#000000';
                btnRandomMode.style.borderColor = '#000000';
            }
        }
    }

    function updateModeSelect(mode) {
        if (!modeSelect) return;
        const webMode = modeToWeb(mode);
        const optionExists = Array.from(modeSelect.options).some(option => option.value === webMode);
        if (optionExists) {
            modeSelect.value = webMode;
        }
    }

    async function updateSettings() {
        if (guardEmergency()) return false;
        const result = await sendApi('/api/control/settings', 'POST', {
            speed: currentSpeed,
            interval: currentInterval,
            randomize: currentMode === 'custom' ? isRandomModeEnabled : false
        });

        if (checkError(result)) return false;

        if (result.speed !== undefined) currentSpeed = Number(result.speed);
        if (result.interval !== undefined) currentInterval = Number(result.interval);
        if (result.randomize !== undefined && currentMode === 'custom') {
            isRandomModeEnabled = Boolean(result.randomize);
        }

        renderSettings();
        await saveMachineSettings();
        return true;
    }

    async function applyMode(mode) {
        if (guardEmergency()) return;
        const espMode = modeToESP32(mode);
        currentMode = espMode;

        if (mode === 'easy' || mode === 'beginner') {
            currentSpeed = 40;
            currentInterval = 4;
            currentMode = 'beginner';
            isRandomModeEnabled = false;
            isRandomRunning = false;
        } else if (mode === 'medium' || mode === 'intermediate') {
            currentSpeed = 65;
            currentInterval = 3;
            currentMode = 'intermediate';
            isRandomModeEnabled = false;
            isRandomRunning = false;
        } else if (mode === 'hard' || mode === 'advanced') {
            currentSpeed = 90;
            currentInterval = 1;
            currentMode = 'advanced';
            isRandomModeEnabled = false;
            isRandomRunning = false;
        } else if (mode === 'custom') {
            currentMode = 'custom';
        }

        renderSettings();
        await saveMachineSettings();

        const result = await sendApi('/api/control/mode', 'POST', { mode: currentMode });
        if (checkError(result)) return;

        if (result.mode && result.mode !== 'random') {
            currentMode = result.mode;
        }

        updateModeSelect(currentMode);
        await updateSettings();
    }

    modeSelect?.addEventListener('change', async () => {
        await applyMode(modeSelect.value);
    });

    $('speedPlus')?.addEventListener('click', async () => {
        if (guardEmergency()) return;
        if (currentMode !== 'custom') return;
        currentSpeed = Math.min(100, currentSpeed + 5);
        renderSettings();
        await updateSettings();
    });

    $('speedMinus')?.addEventListener('click', async () => {
        if (guardEmergency()) return;
        if (currentMode !== 'custom') return;
        currentSpeed = Math.max(10, currentSpeed - 5);
        renderSettings();
        await updateSettings();
    });

    $('intervalPlus')?.addEventListener('click', async () => {
        if (guardEmergency()) return;
        if (currentMode !== 'custom') return;
        currentInterval = Math.min(10, currentInterval + 1);
        renderSettings();
        await updateSettings();
    });

    $('intervalMinus')?.addEventListener('click', async () => {
        if (guardEmergency()) return;
        if (currentMode !== 'custom') return;
        currentInterval = Math.max(1, currentInterval - 1);
        renderSettings();
        await updateSettings();
    });

    // ==============================
    // API LOGIN & REGIS
    // ==============================
    let isLoginBusy = false;

    $('btn-submit-login')?.addEventListener('click', async (e) => {
        e.preventDefault();
        if (isLoginBusy) return;

        const username = $('login-username')?.value.trim() || '';
        const password = $('login-password')?.value || '';

        if (!username || !password) {
            alert('Username dan password harus diisi.');
            return;
        }

        isLoginBusy = true;
        const btnLogin = $('btn-submit-login');
        if (btnLogin) btnLogin.disabled = true;

        try {
            let userMac = '';
            try {
                userMac = await fetchCurrentDeviceMac();
            } catch (error) {
                console.error('Gagal mengambil MAC address saat login:', error);
            }

            if (!userMac) {
                try {
                    await new Promise(resolve => setTimeout(resolve, 350));
                    userMac = await fetchCurrentDeviceMac();
                } catch (retryError) {
                    console.error('Retry gagal mengambil MAC address saat login:', retryError);
                }
            }

            if (!userMac && lastForgotMac) {
                userMac = lastForgotMac;
            }

            loadingOverlay?.classList.remove('hidden');

            const result = await sendPhpApi('login', {
                username: username,
                password: password,
                mac_address: userMac
            });

            loadingOverlay?.classList.add('hidden');

            if (result.status === 'success' && result.token) {
                setAuthToken(result.token);

                showPage(controlPage);
                await loadMachineSettings();
                await refreshStatus();
                startSessionHeartbeat();

                if (statusTimer) clearInterval(statusTimer);
                statusTimer = setInterval(refreshStatus, 3000);
            } else {
                alert(result.message || 'Login gagal. Periksa username dan password.');
            }
        } finally {
            isLoginBusy = false;
            if (btnLogin) btnLogin.disabled = false;
            loadingOverlay?.classList.add('hidden');
        }
    });

    $('btn-to-register')?.addEventListener('click', () => showPage(registerPage));

    $('btn-submit-register')?.addEventListener('click', async (e) => {
        e.preventDefault();
        const username = $('reg-username')?.value.trim() || '';
        const password = $('reg-password')?.value || '';
        const confirmPassword = $('reg-confirm-password')?.value || '';

        if (!username || !password || !confirmPassword) {
            alert('Semua kolom registrasi harus diisi.');
            return;
        }

        if (password !== confirmPassword) {
            alert('Konfirmasi password tidak sama.');
            return;
        }

        let userMac = '';
        try {
            userMac = await fetchCurrentDeviceMac();
        } catch (error) {
            console.error('Gagal mengambil MAC address:', error);
        }

        if (!userMac) {
            alert('MAC address HP/perangkat belum terbaca. Pastikan perangkat terhubung ke Wi-Fi PingPong-Machine.');
            return;
        }

        const result = await sendPhpApi('register', {
            username: username,
            password: password,
            mac_address: userMac
        });

        if (result.status === 'success') {
            alert(result.message || 'Registrasi berhasil. Silakan login.');
            $('reg-username').value = '';
            $('reg-password').value = '';
            $('reg-confirm-password').value = '';
            showPage(loginPage);
        } else {
            alert(result.message || 'Registrasi gagal.');
        }
    });

    $('link-forgot')?.addEventListener('click', (e) => {
        e.preventDefault();
        lastForgotMac = '';
        $('forgot-step-1')?.classList.remove('hidden');
        $('forgot-step-2')?.classList.add('hidden');
        if ($('forgot-username')) {
            $('forgot-username').value = '';
            $('forgot-username').disabled = false;
        }
        if ($('forgot-new-password')) $('forgot-new-password').value = '';
        if ($('forgot-confirm-password')) $('forgot-confirm-password').value = '';
        showPage(forgotPage);
    });

    $('btn-submit-verify')?.addEventListener('click', async (e) => {
        e.preventDefault();
        const username = $('forgot-username')?.value.trim() || '';

        if (!username) {
            alert('Username harus diisi.');
            return;
        }

        let userMac = '';
        try {
            userMac = await fetchCurrentDeviceMac();
        } catch (error) {
            console.error('Gagal mengambil MAC address:', error);
        }

        if (!userMac) {
            alert('MAC address perangkat tidak terbaca. Pastikan terhubung ke jaringan mesin.');
            return;
        }

        loadingOverlay?.classList.remove('hidden');

        const result = await sendPhpApi('forgot_verify', {
            username: username,
            mac_address: userMac
        });

        loadingOverlay?.classList.add('hidden');

        if (result.status === 'success') {
            lastForgotMac = userMac;
            alert('Verifikasi berhasil! Silakan masukkan password baru Anda.');
            $('forgot-username').disabled = true;
            $('forgot-step-1')?.classList.add('hidden');
            $('forgot-step-2')?.classList.remove('hidden');
        } else {
            lastForgotMac = '';
            alert(result.message || 'Akses ditolak! Username atau perangkat tidak cocok.');
        }
    });

    $('btn-submit-reset-pw')?.addEventListener('click', async (e) => {
        e.preventDefault();
        const username = $('forgot-username')?.value.trim() || '';
        const newPassword = $('forgot-new-password')?.value || '';
        const confirmPassword = $('forgot-confirm-password')?.value || '';

        if (!newPassword || !confirmPassword) {
            alert('Semua kolom password harus diisi.');
            return;
        }

        if (newPassword !== confirmPassword) {
            alert('Konfirmasi password baru tidak cocok.');
            return;
        }

        let userMac = lastForgotMac;
        try {
            const latestMac = await fetchCurrentDeviceMac();
            if (latestMac) userMac = latestMac;
        } catch (error) {
            console.error('Gagal mengambil MAC address saat reset:', error);
        }

        loadingOverlay?.classList.remove('hidden');

        const result = await sendPhpApi('forgot_reset', {
            username: username,
            newPassword: newPassword,
            mac_address: userMac
        });

        loadingOverlay?.classList.add('hidden');

        if (result.status === 'success') {
            lastForgotMac = '';
            alert('Password berhasil diperbarui! Silakan login kembali.');
            if ($('forgot-username')) $('forgot-username').disabled = false;
            showPage(loginPage);
        } else {
            alert(result.message || 'Akses ditolak! Gagal memperbarui password.');
        }
    });

    $('btn-to-login')?.addEventListener('click', () => {
        lastForgotMac = '';
        showPage(loginPage);
    });
    $('btn-forgot-to-login')?.addEventListener('click', () => {
        lastForgotMac = '';
        if ($('forgot-username')) $('forgot-username').disabled = false;
        showPage(loginPage);
    });

    // ==============================
    // API MOVE (ESP32) - D-PAD
    // ==============================
    const movementButtons = {
        btnUp: 'up',
        btnDown: 'down',
        btnLeft: 'left',
        btnRight: 'right',
        btnUpLeft: 'upleft',
        btnUpRight: 'upright',
        btnDownLeft: 'downleft',
        btnDownRight: 'downright'
    };

    Object.entries(movementButtons).forEach(([id, direction]) => {
        const btn = $(id);
        if (!btn) return;

        let moveInterval = null;

        const stopThisMoveLoop = () => {
            if (moveInterval !== null) {
                clearInterval(moveInterval);
                moveInterval = null;
            }
        };

        const prevClearAll = clearAllMoveLoops;
        clearAllMoveLoops = () => {
            prevClearAll();
            stopThisMoveLoop();
        };

        const startMoving = async (e) => {
            e.preventDefault();
            if (!isDpadAllowed()) {
                stopThisMoveLoop();
                return;
            }
            if (guardEmergency()) return;
            if (currentMode !== 'custom') return;
            if (moveInterval !== null) return;

            currentDirection = direction;
            await sendApi('/api/control/move', 'POST', { direction: direction });

            moveInterval = setInterval(async () => {
                if (!isDpadAllowed()) {
                    stopThisMoveLoop();
                    return;
                }
                await sendApi('/api/control/move', 'POST', { direction: direction });
            }, 200);
        };

        const stopMoving = async (e) => {
            e.preventDefault();
            const wasMoving = moveInterval !== null;
            stopThisMoveLoop();

            if (wasMoving && currentMode === 'custom') {
                currentDirection = 'stop';
                await sendApi('/api/control/move', 'POST', { direction: 'stop' });
            }
        };

        btn.addEventListener('pointerdown', startMoving);
        btn.addEventListener('pointerup', stopMoving);
        btn.addEventListener('pointercancel', stopMoving);
        window.addEventListener('pointerup', stopMoving);
        window.addEventListener('blur', stopMoving);
    });

    $('btnResetPos')?.addEventListener('click', async () => {
        clearAllMoveLoops();
        if (!isDpadAllowed()) return;
        if (guardEmergency()) return;
        if (currentMode !== 'custom') return;
        const result = await sendApi('/api/control/reset', 'POST', {});
        if (checkError(result)) return;

        currentMode = result.mode || 'custom';
        currentSpeed = Number(result.speed ?? 75);
        currentInterval = Number(result.interval ?? 2);
        currentDirection = 'stop';
        isRandomModeEnabled = false;
        isLauncherRunning = false;
        isRandomRunning = false;

        updateModeSelect(currentMode);
        renderSettings();
        await saveMachineSettings();

        alert('Pengaturan berhasil direset.');
    });

    // ==============================
    // TOMBOL FITUR ACAK DALAM MODE CUSTOM
    // ==============================
    btnRandomMode?.addEventListener('click', async () => {
        if (guardEmergency()) return;
        if (currentMode !== 'custom') return;

        isRandomModeEnabled = !isRandomModeEnabled;
        isRandomRunning = isRandomModeEnabled && isLauncherRunning;

        if (isRandomModeEnabled) {
            clearAllMoveLoops();
            currentDirection = 'stop';
        }

        renderSettings();

        const result = await sendApi('/api/control/random', 'POST', {
            randomize: isRandomModeEnabled
        });
        if (result && result.status !== 'error' && result.randomize !== undefined) {
            isRandomModeEnabled = Boolean(result.randomize);
            renderSettings();
        }
        await saveMachineSettings();
    });

    // ==============================
    // API START / STOP (FIXED TOGGLE)
    // ==============================
    btnStart?.addEventListener('click', async () => {
        if (guardEmergency()) return;
        if (isActionBusy) return;
        isActionBusy = true;

        try {
            const action = isLauncherRunning ? 'stop' : 'start';
            const effectiveRandomize = (currentMode === 'custom') ? isRandomModeEnabled : false;

            if (action === 'start') {
                clearAllMoveLoops();
                currentDirection = 'stop';
                trainingStartTime = new Date();
                startUptimeTimer();
                startSessionHeartbeat();
            } else {
                stopUptimeTimer();
            }

            const result = await sendApi('/api/control/start', 'POST', {
                action: action,
                mode: currentMode,
                speed: currentSpeed,
                interval: currentInterval,
                randomize: effectiveRandomize
            });

           if (result.status !== 'error') {
                if (action === 'start') {
                    isLauncherRunning = true;
                    isRandomRunning = (currentMode === 'custom') && isRandomModeEnabled;
                    renderSettings();

                    const saveRes = await sendPhpApi('save_training', {
                        mode: currentMode,
                        speed: currentSpeed,
                        interval: currentInterval,
                        status: 'running',
                        duration: 0,
                        notes: `Latihan mode ${currentMode}${effectiveRandomize ? ' (acak aktif)' : ''} dengan kecepatan ${currentSpeed}%`
                    });
                    if (saveRes?.unauthorized) {
                        clearLocalSession(saveRes.message || 'Sesi Anda telah kedaluwarsa, silakan login ulang.');
                    }
                } else {
                    clearHlkCountdown();
                    isPlayerInHLKRange = true;
                    hlkOverlay?.classList.add('hidden');
                    const durationSeconds = getElapsedSessionSeconds();
                    resetSessionTimerState();
                    isLauncherRunning = false;
                    isRandomRunning = false;
                    renderSettings();

                    const saveRes = await sendPhpApi('save_training', {
                        mode: currentMode,
                        speed: currentSpeed,
                        interval: currentInterval,
                        status: 'completed',
                        duration: durationSeconds,
                        notes: `Latihan mode ${currentMode}${effectiveRandomize ? ' (acak aktif)' : ''} selesai dengan kecepatan ${currentSpeed}%`
                    });
                    if (saveRes?.unauthorized) {
                        clearLocalSession(saveRes.message || 'Sesi Anda telah kedaluwarsa, silakan login ulang.');
                    }
                }
            } else {
                if (action === 'stop') {
                    clearHlkCountdown();
                    isPlayerInHLKRange = true;
                    hlkOverlay?.classList.add('hidden');
                    const durationSeconds = getElapsedSessionSeconds();
                    resetSessionTimerState();
                    isLauncherRunning = false;
                    isRandomRunning = false;
                    renderSettings();

                    const saveRes = await sendPhpApi('save_training', {
                        mode: currentMode,
                        speed: currentSpeed,
                        interval: currentInterval,
                        status: 'completed',
                        duration: durationSeconds,
                        notes: `Latihan mode ${currentMode}${effectiveRandomize ? ' (acak aktif)' : ''} selesai dengan kecepatan ${currentSpeed}%`
                    });
                    if (saveRes?.unauthorized) {
                        clearLocalSession(saveRes.message || 'Sesi Anda telah kedaluwarsa, silakan login ulang.');
                    }
                } else {
                    isLauncherRunning = true;
                    isRandomRunning = (currentMode === 'custom') && isRandomModeEnabled;
                    renderSettings();
                }
            }
        } finally {
            isActionBusy = false;
        }
    });

    // ==============================
    // EMERGENCY STOP HANDLER (FIXED TOGGLE ON/OFF)
    // ==============================
    btnEmergency?.addEventListener('click', async () => {
        if (isActionBusy) return;
        isActionBusy = true;

        try {
            if (!isEmergencyActive) {
                const hadActiveSession = isLauncherRunning || Boolean(trainingStartTime) || machineUptimeSeconds > 0;
                const durationSeconds = getElapsedSessionSeconds();
                const effectiveRandomize = (currentMode === 'custom') ? isRandomModeEnabled : false;

                clearAllMoveLoops();
                resetSessionTimerState();
                isEmergencyActive = true;
                isLauncherRunning = false;
                isRandomRunning = false;
                currentDirection = 'stop';

                if (statusTimer) {
                    clearInterval(statusTimer);
                    statusTimer = null;
                }

                renderSettings();

                let res = await sendApi('/api/control/emergency', 'POST', { active: true });
                if (res.status === 'error') {
                    await sendApi('/api/control/emergency', 'POST', { active: true });
                }

                if (hadActiveSession) {
                    const saveRes = await sendPhpApi('save_training', {
                        mode: currentMode,
                        speed: currentSpeed,
                        interval: currentInterval,
                        status: 'emergency',
                        duration: durationSeconds,
                        notes: `Berhenti darurat saat latihan mode ${currentMode}${effectiveRandomize ? ' (acak aktif)' : ''} (${currentSpeed}%)`
                    });
                    if (saveRes?.unauthorized) {
                        clearLocalSession(saveRes.message || 'Sesi Anda telah kedaluwarsa, silakan login ulang.');
                        return;
                    }
                }

                alert('BERHENTI DARURAT AKTIF! Seluruh modul kontrol dikunci. Pastikan kondisi aman sebelum mematikan darurat.');
            } else {
                isEmergencyActive = false;
                renderSettings();

                await sendApi('/api/control/emergency', 'POST', { active: false });

                if (!statusTimer) {
                    statusTimer = setInterval(refreshStatus, 3000);
                }
                alert('Mode Berhenti Darurat dimatikan. Sistem kembali normal.');
            }
        } finally {
            isActionBusy = false;
        }
    });

    // ==============================
    // LOGIKA SENSOR HLK (IDLE & RESUME)
    // ==============================
    function clearHlkCountdown() {
        if (hlkResumeCountdownTimer) {
            clearInterval(hlkResumeCountdownTimer);
            hlkResumeCountdownTimer = null;
        }
        isHlkCountdownActive = false;
    }

    function startHlkResumeCountdown(initialSec = 5) {
        clearHlkCountdown();
        isPlayerInHLKRange = true;
        isHlkCountdownActive = true;

        let countdown = Math.max(1, Number(initialSec) || 5);
        if (hlkStatusTitle) hlkStatusTitle.textContent = 'Pemain Terdeteksi!';
        if (hlkStatusDesc) hlkStatusDesc.textContent = 'Persiapkan diri Anda, mesin akan berlanjut setelah hitung mundur selesai.';
        if (hlkTimerSpan) hlkTimerSpan.textContent = countdown;
        hlkCountdownBox?.classList.remove('hidden');
        hlkOverlay?.classList.remove('hidden');

        hlkResumeCountdownTimer = setInterval(() => {
            countdown--;

            if (countdown > 0) {
                if (hlkTimerSpan) hlkTimerSpan.textContent = countdown;
                return;
            }

            if (hlkTimerSpan) hlkTimerSpan.textContent = 0;
            clearHlkCountdown();
            hlkOverlay?.classList.add('hidden');
        }, 1000);
    }

    function handleHlkSensorStatus(inRange, resumeSec = 0) {
        const activeOrPausedOrCounting = isLauncherRunning || !isPlayerInHLKRange || isHlkCountdownActive || resumeSec > 0;
        if (!activeOrPausedOrCounting) return;

        if (!inRange) {
            clearHlkCountdown();
            isPlayerInHLKRange = false;

            hlkCountdownBox?.classList.add('hidden');
            if (hlkStatusTitle) hlkStatusTitle.textContent = 'Pemain Tidak Dalam Range HLK';
            if (hlkStatusDesc) hlkStatusDesc.textContent = 'Mesin di-pause sementara. Silakan kembali ke area latihan.';
            hlkOverlay?.classList.remove('hidden');
            return;
        }

        if (inRange && !isHlkCountdownActive && (!isPlayerInHLKRange || resumeSec > 0)) {
            startHlkResumeCountdown(resumeSec > 0 ? resumeSec : 5);
        }
    }

    async function refreshStatus() {
        if (isActionBusy || isHlkCountdownActive) return;

        const result = await sendApi('/api/status', 'GET');
        if (result.status === 'error') return;

        const prevEmergency = isEmergencyActive;
        const prevRunning = isLauncherRunning;

        if (result.emergency !== undefined) {
            isEmergencyActive = Boolean(result.emergency);
        }

        if (result.hlk_in_range !== undefined || result.hlk_resume_sec !== undefined) {
            const nextInRange = result.hlk_in_range !== undefined ? Boolean(result.hlk_in_range) : isPlayerInHLKRange;
            const nextResumeSec = result.hlk_resume_sec !== undefined ? Number(result.hlk_resume_sec) : 0;
            handleHlkSensorStatus(nextInRange, nextResumeSec);
        }

        if (!isHlkCountdownActive) {
            if (result.state !== undefined) {
                isLauncherRunning = !isEmergencyActive && (result.state === 'running');
            }
            if ((!isLauncherRunning || isPlayerInHLKRange) && hlkOverlay && !hlkOverlay.classList.contains('hidden')) {
                hlkOverlay.classList.add('hidden');
            }
        }
        
        if (!prevEmergency && isEmergencyActive && (prevRunning || trainingStartTime)) {
            const durationSeconds = getElapsedSessionSeconds();
            resetSessionTimerState();
            const saveRes = await sendPhpApi('save_training', {
                mode: currentMode,
                speed: currentSpeed,
                interval: currentInterval,
                status: 'emergency',
                duration: durationSeconds,
                notes: `Berhenti darurat terdeteksi pada mode ${currentMode}`
            });
            if (saveRes?.unauthorized) {
                clearLocalSession(saveRes.message || 'Sesi Anda telah kedaluwarsa, silakan login ulang.');
                return;
            }
        } else if (prevRunning && !isLauncherRunning && !isEmergencyActive && result.state === 'stopped') {
            const durationSeconds = getElapsedSessionSeconds();
            resetSessionTimerState();
            const saveRes = await sendPhpApi('save_training', {
                mode: currentMode,
                speed: currentSpeed,
                interval: currentInterval,
                status: 'stopped',
                duration: durationSeconds,
                notes: `Latihan mode ${currentMode} berhenti`
            });
            if (saveRes?.unauthorized) {
                clearLocalSession(saveRes.message || 'Sesi Anda telah kedaluwarsa, silakan login ulang.');
                return;
            }
        }

        if (result.mode && result.mode !== 'random') {
            currentMode = result.mode;
            updateModeSelect(currentMode);
        }

        if (result.speed !== undefined) currentSpeed = Number(result.speed);
        if (result.interval !== undefined) currentInterval = Number(result.interval);
        if (result.randomize !== undefined && currentMode === 'custom') {
            isRandomModeEnabled = Boolean(result.randomize);
        }
        if (result.direction !== undefined) currentDirection = result.direction;
        isRandomRunning = isLauncherRunning && (currentMode === 'custom') && isRandomModeEnabled;

        renderSettings();
    }

    // ==============================
    // STANDAR TIPHON & QOS JARINGAN
    // ==============================
    function calculateTiphonQoS(latency, packetLoss, jitter) {
        let latencyScore = 4;
        if (latency > 450) latencyScore = 1;
        else if (latency > 300) latencyScore = 2;
        else if (latency > 150) latencyScore = 3;

        let packetLossScore = 4;
        if (packetLoss > 25) packetLossScore = 1;
        else if (packetLoss > 15) packetLossScore = 2;
        else if (packetLoss > 3) packetLossScore = 3;

        let jitterScore = 4;
        if (jitter > 225) jitterScore = 1;
        else if (jitter > 125) jitterScore = 2;
        else if (jitter > 75) jitterScore = 3;

        const avgScore = (latencyScore + packetLossScore + jitterScore) / 3;

        if (avgScore >= 3.8) return 'Sangat Baik';
        if (avgScore >= 3.0) return 'Baik';
        if (avgScore >= 2.0) return 'Cukup';
        return 'Buruk';
    }

    async function checkQoS() {
        const qosCards = qosPage?.querySelectorAll('.qos-metric-value');
        const overallStatusElem = $('qos-overall-status');
        if (!qosCards || qosCards.length < 4) return;

        const startTime = performance.now();

        try {
            const response = await fetch(`${ESP32_IP}/api/ping`, { method: 'GET', mode: 'cors' });
            if (!response.ok) throw new Error(`HTTP ${response.status}`);

            const latency = Math.max(1, Math.round(performance.now() - startTime));
            const data = await response.json();

            const packetLoss = data.packet_loss !== undefined ? parseFloat(data.packet_loss) : 0;
            const rawThroughput = data.throughput ?? data.bandwidth ?? 0;
            const throughputKbps = parseFloat(rawThroughput) || 0;
            const jitter = data.jitter !== undefined ? parseFloat(data.jitter) : 0;

            qosCards[0].textContent = `${latency} ms`;
            qosCards[1].textContent = `${packetLoss}%`;
            qosCards[2].textContent = `${throughputKbps} Kbps`;
            qosCards[3].textContent = `${jitter} ms`;

            if (overallStatusElem) {
                overallStatusElem.textContent = calculateTiphonQoS(latency, packetLoss, jitter);
            }
        } catch (err) {
            qosCards[0].textContent = `- ms`;
            qosCards[1].textContent = `- %`;
            qosCards[2].textContent = `- Kbps`;
            qosCards[3].textContent = `- ms`;

            if (overallStatusElem) {
                overallStatusElem.textContent = 'Tidak Terhubung';
            }
        }
    }

    let qosTimer = null;
    $('btn-to-qos')?.addEventListener('click', () => {
        showPage(qosPage);
        checkQoS();
        if (qosTimer) clearInterval(qosTimer);
        qosTimer = setInterval(checkQoS, 2000);
    });

    $('btn-qos-back')?.addEventListener('click', () => {
        if (qosTimer) {
            clearInterval(qosTimer);
            qosTimer = null;
        }
        showPage(controlPage);
    });

    // ==============================
    // HISTORI LATIHAN
    // ==============================
    async function loadHistoryData() {
        const list = historyPage?.querySelector('.history-list');
        if (!list) return;

        list.innerHTML = '<div class="history-card" style="text-align:center;">Memuat data histori dari database...</div>';

        const filterSelect = $('timeFilter');
        let filterValue = 'all';
        if (filterSelect) {
            const selectedText = filterSelect.value.toLowerCase();
            if (selectedText.includes('hari ini')) {
                filterValue = 'today';
            } else if (selectedText.includes('minggu ini')) {
                filterValue = 'week';
            } else if (selectedText.includes('bulan ini')) {
                filterValue = 'month';
            } else {
                filterValue = 'all';
            }
        }

        const result = await sendPhpApi('get_history', { filter: filterValue });

        if (result.unauthorized) {
            clearLocalSession(result.message || 'Sesi Anda telah kedaluwarsa, silakan login ulang.');
            return;
        }

        if (result.status !== 'success') {
            list.innerHTML = `<div class="history-card" style="text-align:center; color:red;">${result.message || 'Gagal memuat histori.'}</div>`;
            return;
        }

        const statsValues = historyPage.querySelectorAll('.stat-value');
        if (statsValues.length >= 3 && result.summary) {
            statsValues[0].innerHTML = `${result.summary.total_sesi} <span class="stat-unit">sesi</span>`;
            statsValues[1].innerHTML = `${result.summary.total_durasi_jam} <span class="stat-unit">jam</span>`;
            statsValues[2].innerHTML = `${result.summary.rata_rata_mnt} <span class="stat-unit">mnt</span>`;
        }

        list.innerHTML = '';

        if (!result.history || result.history.length === 0) {
            list.innerHTML = '<div class="history-card" style="text-align:center;">Belum ada riwayat aktivitas latihan untuk filter ini.</div>';
            return;
        }

        result.history.forEach(item => {
            let diffSec = 0;
            if (item.duration_seconds !== undefined && item.duration_seconds !== null && Number(item.duration_seconds) > 0) {
                diffSec = Number(item.duration_seconds);
            } else if (item.started_at && item.ended_at) {
                const start = new Date(String(item.started_at).replace(' ', 'T'));
                const end = new Date(String(item.ended_at).replace(' ', 'T'));
                diffSec = Math.floor((end - start) / 1000);
            }
            if (isNaN(diffSec) || diffSec < 0) diffSec = 0;

            const durasiMnt = Math.floor(diffSec / 60);
            const sisaDetik = diffSec % 60;

            const badgeClass = item.status === 'completed'
                ? 'badge-gray'
                : (item.status === 'stopped' ? 'badge-yellow' : 'badge-red');

            const card = document.createElement('div');
            card.className = 'history-card';
            card.innerHTML = `
                <div class="card-top">
                    <div>
                        <div class="card-date">Mode: ${item.mode.toUpperCase()}</div>
                        <div class="card-time">${item.started_at}</div>
                    </div>
                    <span class="badge ${badgeClass}">${item.status}</span>
                </div>
                <div class="card-duration">⏱ Durasi Latihan: <strong>${durasiMnt} menit ${sisaDetik} detik</strong> (${diffSec} total detik)</div>
                <div class="card-metrics">
                    <div>
                        <span class="metric-label">KECEPATAN</span>
                        <span class="metric-val">${item.speed}%</span>
                    </div>
                    <div>
                        <span class="metric-label">INTERVAL</span>
                        <span class="metric-val">${item.interval_seconds} dtk</span>
                    </div>
                </div>
                ${item.notes ? `<p class="subtitle" style="margin-top:4px;">Catatan: ${item.notes}</p>` : ''}
            `;
            list.appendChild(card);
        });
    }

    $('btn-to-history')?.addEventListener('click', async () => {
        showPage(historyPage);
        await loadHistoryData();
    });

    $('timeFilter')?.addEventListener('change', async () => {
        await loadHistoryData();
    });

    $('btn-history-back')?.addEventListener('click', () => showPage(controlPage));

    $('btnLogout')?.addEventListener('click', async (e) => {
        e.preventDefault();
        const currentToken = getAuthToken();
        const hadActiveSession = isLauncherRunning || Boolean(trainingStartTime) || machineUptimeSeconds > 0;
        const durationSeconds = getElapsedSessionSeconds();
        const effectiveRandomize = (currentMode === 'custom') ? isRandomModeEnabled : false;

        clearAllMoveLoops();
        resetSessionTimerState();
        isLauncherRunning = false;
        isRandomRunning = false;
        currentDirection = 'stop';
        renderSettings();

        if (statusTimer) {
            clearInterval(statusTimer);
            statusTimer = null;
        }
        if (heartbeatTimer) {
            clearInterval(heartbeatTimer);
            heartbeatTimer = null;
        }
        if (timerDisplay) timerDisplay.textContent = '0 Menit';

        try {
            if (hadActiveSession && currentToken) {
                await sendPhpApi('save_training', {
                    mode: currentMode,
                    speed: currentSpeed,
                    interval: currentInterval,
                    status: 'stopped',
                    duration: durationSeconds,
                    notes: `Latihan mode ${currentMode}${effectiveRandomize ? ' (acak aktif)' : ''} dihentikan karena logout`
                });
            }
            if (currentToken) {
                await sendPhpApi('logout', { token: currentToken });
            }
        } catch (err) {
            console.error('Logout error:', err);
        }

        clearLocalSession();
        if ($('login-username')) $('login-username').value = '';
        if ($('login-password')) $('login-password').value = '';
    });

    renderSettings();
});