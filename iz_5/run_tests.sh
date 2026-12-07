#!/bin/bash
# Тестирование задания №5 (UDP, вариант 11).
# bash 3.2 совместимо. Тайминги подобраны так, чтобы сервер был ЖИВ
# в момент динамических действий (таймаут heartbeat = 2500 мс).
BASE=${PORT:-5566}
HOST=127.0.0.1
PIDS=""
LAST_PID=""
PASS=0
FAIL=0

spawn() {
    "$@" > /dev/null 2>&1 &
    LAST_PID=$!
    PIDS="$PIDS $LAST_PID"
    disown 2>/dev/null || true      # убирает сообщения "Killed: 9" от bash
}

kill_all() {
    for p in $PIDS; do kill -9 "$p" 2>/dev/null; done
    wait 2>/dev/null
    PIDS=""; LAST_PID=""
    sleep 0.4
}
trap 'echo ""; echo "--- Очистка ---"; kill_all' EXIT

# ---------- автоматические проверки ----------
expect() {   # описание, файл, regex
    if grep -qE "$3" "$2" 2>/dev/null; then
        echo "  [PASS] $1"; PASS=$((PASS+1))
    else
        echo "  [FAIL] $1"; FAIL=$((FAIL+1))
    fi
}
expect_n() { # описание, файл, regex, минимум
    n=$(grep -cE "$3" "$2" 2>/dev/null); n=${n:-0}
    if [ "$n" -ge "$4" ]; then
        echo "  [PASS] $1 (найдено $n)"; PASS=$((PASS+1))
    else
        echo "  [FAIL] $1 (найдено $n, нужно >= $4)"; FAIL=$((FAIL+1))
    fi
}

start_docs() {  # порт, доп.флаги
    spawn ./hospital_doctor --host $HOST --port "$1" --role duty --num 0 --reconnect $2
    spawn ./hospital_doctor --host $HOST --port "$1" --role duty --num 1 --reconnect $2
    for t in 0 1 2; do
        spawn ./hospital_doctor --host $HOST --port "$1" --role spec --type $t --num 0 --reconnect $2
    done
}

echo "=========================================="
echo "  ЗАДАНИЕ 5 (UDP) — вариант 11"
echo "=========================================="
echo "=== Компиляция ==="
gcc -std=c99 -Wall -Wextra -o hospital_server  hospital_server.c  || exit 1
gcc -std=c99 -Wall -Wextra -o hospital_doctor  hospital_doctor.c  || exit 1
gcc -std=c99 -Wall -Wextra -o hospital_patient hospital_patient.c || exit 1
gcc -std=c99 -Wall -Wextra -o hospital_monitor hospital_monitor.c || exit 1
echo "[OK] 4 программы собраны"
rm -f patient_*.log doctor_*.log monitor_udp.log *_session1.log

# ================= ТЕСТ 1 =================
P=$BASE
echo ""
echo "=== ТЕСТ 1: сервер + врачи + пациенты (порт $P) ==="
spawn ./hospital_server --port $P --patients 8 --duty 2 --seed 42
sleep 0.4
start_docs $P ""
sleep 0.4
for i in $(seq 1 8); do
    spawn ./hospital_patient --host $HOST --port $P --tag $i --seed $((100+i))
    sleep 0.12
done
sleep 8
grep -A9 "ИТОГОВАЯ СТАТИСТИКА" hospital_udp_server.log
expect "все 8 пациентов выписаны" hospital_udp_server.log "Выписано после лечения: +8"
expect "очереди пусты" hospital_udp_server.log "дежурные=0 стоматолог=0 хирург=0 терапевт=0"
expect "профиль Стоматолог зарегистрирован" hospital_udp_server.log "Стоматолог 0 подключился"
expect "профиль Хирург зарегистрирован"     hospital_udp_server.log "Хирург 0 подключился"
expect "профиль Терапевт зарегистрирован"   hospital_udp_server.log "Терапевт 0 подключился"
kill_all

# ================= ТЕСТ 2 =================
P=$((BASE+1))
echo ""
echo "=== ТЕСТ 2: клиент-монитор, комплексная картина (порт $P) ==="
spawn ./hospital_server --port $P --patients 10 --seed 7
sleep 0.4
spawn ./hospital_monitor --host $HOST --port $P --reconnect
sleep 0.3
start_docs $P ""
for i in $(seq 11 20); do
    spawn ./hospital_patient --host $HOST --port $P --tag $i --seed $((200+i))
    sleep 0.12
done
sleep 9
echo "--- Панель монитора (последняя) ---"
grep -A8 "СОСТОЯНИЕ БОЛЬНИЦЫ" monitor_udp.log | tail -9
expect "монитор зарегистрирован"        hospital_udp_server.log "Монитор #0 подключился"
expect "панель состояния отрисована"    monitor_udp.log "СОСТОЯНИЕ БОЛЬНИЦЫ"
expect "все 10 пациентов выписаны"      hospital_udp_server.log "Выписано после лечения: +10"
kill_all

# ================= ТЕСТ 3: динамика мониторов =================
# Длинная смена: 20 пациентов × (800 осмотр + 1200 лечение) → сервер жив ~12 с
P=$((BASE+2))
echo ""
echo "=== ТЕСТ 3: ДВА монитора, отключение/подключение (порт $P) ==="
spawn ./hospital_server --port $P --patients 20 --seed 7
sleep 0.4
spawn ./hospital_monitor --host $HOST --port $P --reconnect --quiet   # монитор A
sleep 0.3
start_docs $P ""
for i in $(seq 21 40); do
    spawn ./hospital_patient --host $HOST --port $P --tag $i --exam 800 --treat 1200
    sleep 0.15
done
sleep 1.5
echo ">>> Подключаем ВТОРОЙ монитор"
spawn ./hospital_monitor --host $HOST --port $P --reconnect --quiet   # монитор B
MON_B=$LAST_PID
sleep 2
echo ">>> Отключаем второй монитор (pid $MON_B)"
kill -9 "$MON_B" 2>/dev/null
sleep 3.5                      # > 2500 мс → сервер зафиксирует таймаут
echo ">>> Подключаем второй монитор СНОВА"
spawn ./hospital_monitor --host $HOST --port $P --reconnect --quiet
sleep 6
echo "--- События мониторов ---"
grep "Монитор #" hospital_udp_server.log
expect_n "монитор #1 подключался дважды" hospital_udp_server.log "Монитор #1 подключился" 2
expect   "монитор #1 отключён по таймауту" hospital_udp_server.log "Монитор #1 отключён"
expect   "пациенты продолжали обслуживаться" hospital_udp_server.log "ВЫПИСАН"
kill_all

# ================= ТЕСТ 4: kill -9 врача =================
# 14 пациентов × 1200 мс осмотр → сервер жив ~13 с, врач гарантированно занят
P=$((BASE+3))
echo ""
echo "=== ТЕСТ 4: kill -9 ВРАЧА во время осмотра и перезапуск (порт $P) ==="
spawn ./hospital_server --port $P --patients 14 --seed 99
sleep 0.4
spawn ./hospital_doctor --host $HOST --port $P --role duty --num 0 --reconnect
D0=$LAST_PID
spawn ./hospital_doctor --host $HOST --port $P --role duty --num 1 --reconnect
for t in 0 1 2; do
    spawn ./hospital_doctor --host $HOST --port $P --role spec --type $t --num 0 --reconnect
done
sleep 0.4
for i in $(seq 51 64); do
    spawn ./hospital_patient --host $HOST --port $P --tag $i --exam 1200 --treat 1500
    sleep 0.12
done
sleep 0.6
cp doctor_duty0_0.log doctor_duty0_session1.log 2>/dev/null
echo ">>> kill -9 дежурного врача 0 (pid $D0) — он занят осмотром"
kill -9 "$D0" 2>/dev/null
sleep 3.2                      # таймаут 2500 мс → пациент вернётся в очередь
echo ">>> Перезапуск дежурного врача 0"
spawn ./hospital_doctor --host $HOST --port $P --role duty --num 0 --reconnect
sleep 11
echo "--- Возврат пациента в очередь ---"
grep -E "ОТКЛЮЧЁН|возвращён|подключился и готов" hospital_udp_server.log
grep -A9 "ИТОГОВАЯ СТАТИСТИКА" hospital_udp_server.log
expect "врач отключён и пациент возвращён" hospital_udp_server.log "возвращён в начало очереди"
expect "врач переподключился"              hospital_udp_server.log "Дежурный врач 0 подключился и готов"
expect "все 14 пациентов выписаны"         hospital_udp_server.log "Выписано после лечения: +14"
kill_all

# ================= ТЕСТ 5: resume пациента по tag =================
# 6 пациентов: осмотр 900, лечение 2500 → сервер жив ~8 с
P=$((BASE+4))
echo ""
echo "=== ТЕСТ 5: пациент отключается и ВОЗОБНОВЛЯЕТ по tag (порт $P) ==="
spawn ./hospital_server --port $P --patients 6 --seed 5
sleep 0.4
spawn ./hospital_doctor --host $HOST --port $P --role duty --num 0 --reconnect
spawn ./hospital_doctor --host $HOST --port $P --role duty --num 1 --reconnect
for t in 0 1 2; do
    spawn ./hospital_doctor --host $HOST --port $P --role spec --type $t --num 0 --reconnect
done
sleep 0.4
spawn ./hospital_patient --host $HOST --port $P --tag 77 --exam 900 --treat 2500
P77=$LAST_PID
for i in 78 79 80 81 82; do
    spawn ./hospital_patient --host $HOST --port $P --tag $i --exam 900 --treat 2500
    sleep 0.12
done
sleep 0.5
cp patient_77.log patient_77_session1.log 2>/dev/null
echo ">>> kill -9 пациента tag=77 (pid $P77) — он остаётся в модели"
kill -9 "$P77" 2>/dev/null
sleep 3.5                      # детект 2.5 с + лечение продолжается без клиента
echo ">>> Перезапуск пациента tag=77 — сервер должен узнать его"
spawn ./hospital_patient --host $HOST --port $P --tag 77 --reconnect
sleep 5
echo "--- События сервера ---"
grep -E "ПЕРЕПОДКЛЮЧИЛСЯ|остаётся в модели" hospital_udp_server.log
echo "--- Журнал пациента 77 (сессия 1) ---"; cat patient_77_session1.log 2>/dev/null
echo "--- Журнал пациента 77 (сессия 2) ---"; cat patient_77.log
grep -A9 "ИТОГОВАЯ СТАТИСТИКА" hospital_udp_server.log
expect "пациент остался в модели"        hospital_udp_server.log "остаётся в модели"
expect "пациент ПЕРЕПОДКЛЮЧИЛСЯ"         hospital_udp_server.log "ПЕРЕПОДКЛЮЧИЛСЯ \(tag=77\)"
expect "пациент 77 получил выписку"      patient_77.log "ВЫПИСАН"
expect "все 6 пациентов выписаны"        hospital_udp_server.log "Выписано после лечения: +6"
kill_all

# ================= ТЕСТ 6: доказательство ARQ =================
P=$((BASE+5))
echo ""
echo "=== ТЕСТ 6: 25% потерь + 15% дублей (порт $P) ==="
spawn ./hospital_server --port $P --patients 8 --seed 11 --loss 25 --dup 15
sleep 0.4
start_docs $P "--loss 25 --dup 15"
spawn ./hospital_monitor --host $HOST --port $P --reconnect --quiet --loss 25
sleep 0.4
for i in $(seq 91 98); do
    spawn ./hospital_patient --host $HOST --port $P --tag $i --seed $i --reconnect --loss 25 --dup 15
    sleep 0.12
done
sleep 18
grep -A9 "ИТОГОВАЯ СТАТИСТИКА" hospital_udp_server.log
expect "все 8 выписаны ПРИ ПОТЕРЯХ"  hospital_udp_server.log "Выписано после лечения: +8"
expect "дубликаты ARQ обработаны"    hospital_udp_server.log "Обработано дубликатов ARQ: +[1-9]"
expect "очереди пусты при потерях"   hospital_udp_server.log "дежурные=0 стоматолог=0 хирург=0 терапевт=0"
kill_all

# ================= ТЕСТ 7: остановка сервера =================
P=$((BASE+6))
echo ""
echo "=== ТЕСТ 7: SIGINT серверу -> все клиенты выходят (порт $P) ==="
spawn ./hospital_server --port $P --patients 200 --seed 3
SRV=$LAST_PID
sleep 0.4
spawn ./hospital_doctor --host $HOST --port $P --role duty --num 0 --reconnect
spawn ./hospital_monitor --host $HOST --port $P --reconnect --quiet
for i in $(seq 101 106); do
    spawn ./hospital_patient --host $HOST --port $P --tag $i --seed $i --reconnect
done
sleep 2
echo ">>> SIGINT серверу (pid $SRV)"
kill -INT "$SRV" 2>/dev/null
sleep 3
echo "--- Реакция врача ---";    tail -4 doctor_duty0_0.log
echo "--- Реакция монитора ---"; tail -4 monitor_udp.log
echo "--- Реакция пациента ---"; tail -4 patient_101.log
expect "сервер разослал SHUTDOWN"        hospital_udp_server.log "SHUTDOWN отправлен"
expect "врач получил SHUTDOWN"           doctor_duty0_0.log "сервер завершает работу"
expect "монитор получил SHUTDOWN"        monitor_udp.log "сервер завершает работу"
expect "пациент получил SHUTDOWN"        patient_101.log "больница закрывается"
kill_all

echo ""
echo "=========================================="
echo "  ИТОГ: PASS=$PASS  FAIL=$FAIL"
echo "=========================================="