// Linux only. One-way IPC latency, two processes, one packet in flight.
// Лабораторный пример измерения задержки IPC на Linux.
// Измеряем t_rx - t_tx, где t_tx снято непосредственно перед notify(),
// а t_rx — непосредственно после возврата из wait() у получателя.
// В задержку входят отправка, пробуждение, планирование и возврат из wait.
// Не входят передача реальных измерений и расчёт ИНС.
//
// Два процесса, один пакет в полёте: TX -> notify -> RX -> ACK -> TX.
// ACK не входит в измерение, а позволяет безопасно переиспользовать
// единственный слот общей памяти. Такой тест не моделирует очередь
// непрерывно поступающих пакетов при отставании обработчика.
#include "TaskNotify.h"
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <new>
#include <thread>
#include <vector>

// Общая память хранит две временные метки в наносекундах.
// Родитель пишет sent, дочерний процесс пишет received.
// Семафоры обеспечивают порядок доступа: отправка, затем подтверждение,
// поэтому один процесс не перезаписывает данные, которые читает другой.
struct Shared { std::int64_t sent; std::int64_t received; };
// CLOCK_MONOTONIC_RAW — единая монотонная шкала времени для процессов
// на одном Linux. Не зависит от коррекции часов реального времени.
// Переводим секунды и наносекунды в одно 64-битное целое.
static std::int64_t now_ns() {
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t) == -1)
        throw std::system_error(errno, std::generic_category(), "clock_gettime");
    return std::int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}
// Ограничение ожидания 5 с защищает учебный тест от бесконечной
// блокировки, если второй процесс прекратил отвечать.
static void expect(const TaskNotify& task) {
    if (!task.wait(5000)) throw std::runtime_error("Peer timeout");
}
// Проверка параметров: число измерений и период должны быть положительными.
static int positive(const char* s) {
    std::size_t used = 0;
    int x = std::stoi(s, &used);
    if (s[used] || x <= 0) throw std::invalid_argument("Expected positive integer");
    return x;
}
int main(int argc, char** argv) try {
    // Аргументы командной строки: N, период в микросекундах, путь CSV.
    // Например, latency 10000 1000 results.csv — 10 000 проб при 1 кГц.
    const int count = argc > 1 ? positive(argv[1]) : 1000;
    const int period_us = argc > 2 ? positive(argv[2]) : 1000;
    const std::string csv_path = argc > 3 ? argv[3] : "latency.csv";
    // PID родителя добавляем к именам, чтобы параллельные запуски теста
    // не конкурировали за одно имя семафора.
    const auto tag = std::to_string(getpid());
    const auto receiver = "rx_" + tag;
    const auto sender = "tx_" + tag;
    // Регистрируем обратный канал до fork(), чтобы получатель мог
    // сразу отправить подтверждение готовности.
    TaskNotify ack(sender);
    // MAP_SHARED — записи видны обоим процессам;
    // MAP_ANONYMOUS — область не связана с файлом.
    // Создаём отображение до fork(), чтобы ребёнок его унаследовал.
    void* memory = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE,
                        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        throw std::system_error(errno, std::generic_category(), "mmap");
    // Placement new конструирует и инициализирует Shared в уже
    // выделенной общей памяти, не выделяя отдельный участок кучи.
    auto* data = new(memory) Shared{};
    // fork создаёт дочерний процесс: 0 возвращается ребёнку,
    // положительный PID — родителю, -1 — при ошибке.
    pid_t pid = fork();
    if (pid == -1) {
        munmap(memory, sizeof(Shared));
        throw std::system_error(errno, std::generic_category(), "fork");
    }
    // ===== Получатель RX (дочерний процесс) =====
    if (pid == 0) {
        int status = 0;
        try {
            TaskNotify rx(receiver);
            TaskNotify::Target tx(sender);
            // Сообщаем родителю, что прямой канал уже зарегистрирован.
            // Это исключает попытку открыть ещё не созданный семафор.
            tx.notify(); // registration complete
            for (int i = 0; i < count; ++i) {
                // Поток блокируется до очередной пробы.
                // Сразу после пробуждения снимаем конечную метку t_rx.
                expect(rx);
                data->received = now_ns();
                // Подтверждение публикует временную метку и разрешает
                // родителю записать следующую пробу.
                tx.notify(); // timestamp published, sender may reuse slot
            }
        } catch (const std::exception& e) {
            std::cerr << "Receiver: " << e.what() << '\n';
            status = 1;
        }
        munmap(memory, sizeof(Shared));
        // _exit завершает ребёнка без запуска деструктора
        // унаследованного объекта ack: его владельцем остаётся родитель.
        // RX и Target уже освобождены при выходе из блока try.
        _exit(status); // do not destruct the inherited sender registration
    }

    // ===== Передатчик TX (родительский процесс) =====
    // Выделяем память под результаты заранее, чтобы push_back в рабочем
    // цикле не запрашивал дополнительную память у аллокатора.
    std::vector<double> samples;
    samples.reserve(count);
    try {
        // Первое подтверждение — не измерение, а сигнал готовности RX.
        expect(ack);
        TaskNotify::Target rx(receiver);
        // Используем абсолютные точки расписания вместо sleep_for.
        // Так время обработки предыдущей пробы не прибавляется
        // систематически к каждому периоду. При отставании sleep_until
        // может вернуться сразу (тест не эмулирует пропущенные пакеты).
        auto next = std::chrono::steady_clock::now();
        for (int i = 0; i < count; ++i) {
            next += std::chrono::microseconds(period_us);
            std::this_thread::sleep_until(next);
            // Начало измерения: фиксируем t_tx и сразу отправляем событие.
            // Целевой семафор открыт заранее; sem_open не входит в задержку.
            data->sent = now_ns();
            rx.notify();
            // Ждём публикации t_rx. Время обратного подтверждения
            // не используется в формуле задержки.
            expect(ack);
            // Наносекунды -> микросекунды. Без консольного вывода и
            // записи на диск внутри цикла измерения.
            samples.push_back((data->received - data->sent) / 1000.0);
        }
    } catch (...) {
        // Child has a bounded wait; allow its owner to unregister normally.
        // При неудаче ждём завершения дочернего процесса, затем
        // освобождаем отображение и повторно возбуждаем исключение.
        int ignored = 0;
        while (waitpid(pid, &ignored, 0) == -1 && errno == EINTR) {}
        munmap(memory, sizeof(Shared));
        throw;
    }
    // waitpid собирает статус дочернего процесса и освобождает запись
    // о завершившемся процессе. После этого общая память больше не нужна.
    int status = 0;
    pid_t joined;
    do { joined = waitpid(pid, &status, 0); } while (joined == -1 && errno == EINTR);
    munmap(memory, sizeof(Shared));
    if (joined != pid || !WIFEXITED(status) || WEXITSTATUS(status))
        throw std::runtime_error("Receiver failed");

    // ===== Постобработка вне временно-критического цикла =====
    // Сначала CSV в исходном порядке, чтобы можно было построить график
    // задержки во времени и исследовать выбросы.
    std::ofstream out(csv_path);
    if (!out) throw std::runtime_error("Cannot open CSV");
    out << "sample,latency_us\n" << std::fixed << std::setprecision(3);
    int deadline_misses = 0;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        out << i + 1 << ',' << samples[i] << '\n';
        // Сравниваем только задержку IPC с периодом. Это не полная
        // проверка дедлайна ИНС: время вычисления здесь отсутствует.
        if (samples[i] >= period_us) ++deadline_misses;
    }
    out.close();
    if (!out) throw std::runtime_error("CSV write failed");
    // Математическое ожидание и СКО выборки (деление на N).
    // Эти показатели описывают типичную задержку и разброс.
    const double mean = std::accumulate(samples.begin(), samples.end(), 0.0) / count;
    double variance = 0;
    for (double x : samples) variance += (x - mean) * (x - mean);
    // После сортировки доступны минимум, максимум и перцентили.
    // Метод ближайшего ранга: P99 означает, что примерно 99% измерений
    // не превышают найденное значение. Максимум — только наблюдённый,
    // а не гарантированная верхняя граница задержки.
    std::sort(samples.begin(), samples.end());
    auto percentile = [&](double p) {
        return samples[static_cast<std::size_t>(std::ceil(p * samples.size())) - 1];
    };
    std::cout << std::fixed << std::setprecision(3)
              << "Samples: " << count << "\nAll latency values in us\n"
              << "min: " << samples.front() << "\nmean: " << mean
              << "\nstddev: " << std::sqrt(variance / count)
              << "\np50: " << percentile(.50) << "\np95: " << percentile(.95)
              << "\np99: " << percentile(.99) << "\np99.9: " << percentile(.999)
              << "\nmax: " << samples.back()
              << "\nlatency >= period: " << deadline_misses
              << "\nCSV: " << csv_path << '\n';
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
