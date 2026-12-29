// TaskNotify: учебная обёртка над именованными семафорами Linux и Windows.
// Назначение — разбудить другой процесс по имени, не используя активный опрос.
// Семафор хранит только количество событий. Сами данные (например,
// измерения ИНС) нужно передавать отдельно: общей памятью, очередью или сокетом.
//
// Пример: процесс INS создаёт TaskNotify("INS") и вызывает wait().
// Драйвер вызывает notify("INS"), после чего ожидающий поток становится готовым.
// Если уведомление пришло до вызова wait(), оно не теряется: счётчик уже > 0.
// Один успешный wait() расходует ровно одно уведомление.
#pragma once
#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <system_error>
// _WIN32 определяет компилятор под Windows (в том числе 64-битный).
// Условная компиляция позволяет оставить общий C++ API, но использовать
// соответствующие системные функции без сторонних библиотек.
// NOMINMAX запрещает макросы min/max из windows.h.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <climits>
#else
#include <fcntl.h>
#include <semaphore.h>
#include <time.h>
#endif

// Named counting notifications; one owner per name, any number of senders.
// Класс владеет ресурсом ядра (RAII): конструктор регистрирует имя,
// деструктор освобождает ресурс. Копирование запрещено во избежание
// двойного закрытия. Регистрировать одно имя могут не более одного владельца.
class TaskNotify {
#ifdef _WIN32
    // HANDLE — непрозрачный дескриптор объекта ядра Windows.
    // GetLastError() даёт системный код ошибки; преобразуем его в исключение.
    using Handle = HANDLE;
    static void fail(const char* msg) {
        throw std::system_error(static_cast<int>(GetLastError()),
                                std::system_category(), msg);
    }
    static void close(Handle h) noexcept { CloseHandle(h); }
#else
    // POSIX возвращает указатель на представление именованного семафора.
    // Это не указатель, который следует передавать другому процессу:
    // каждый процесс сам открывает семафор по общему имени.
    using Handle = sem_t*;
    static void fail(const char* msg) {
        throw std::system_error(errno, std::generic_category(), msg);
    }
    static void close(Handle h) noexcept { sem_close(h); }
#endif
    // Преобразуем логическое имя (INS, DRIVER) в имя объекта ОС.
    // Проверка ограничивает допустимые символы, а префикс отделяет наши
    // объекты от других именованных ресурсов. Local\ — сессия Windows;
    // в POSIX имя начинается с / и не имеет внутренних косых черт.
    static std::string name(const std::string& n) {
        if (n.empty() || n.size() > 100 ||
            n.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            throw std::invalid_argument("Invalid task name");
#ifdef _WIN32
        return "Local\\tasknotify_" + n;
#else
        return "/tasknotify_" + n;
#endif
    }
    // Открываем уже зарегистрированного получателя, но не создаём его.
    // Если процесс ещё не зарегистрирован, функция сообщает об ошибке.
    // SEMAPHORE_MODIFY_STATE в Win32 достаточно для ReleaseSemaphore.
    // POSIX семафор открывается через sem_open с флагами 0.
    static Handle open(const std::string& n) {
        const auto key = name(n);
#ifdef _WIN32
        auto h = OpenSemaphoreA(SEMAPHORE_MODIFY_STATE, FALSE, key.c_str());
        if (!h) fail("OpenSemaphore");
#else
        auto h = sem_open(key.c_str(), 0);
        if (h == SEM_FAILED) fail("sem_open target");
#endif
        return h;
    }
    // Увеличить счётчик на единицу. Если кто-то ожидает, ОС пробуждает
    // подходящий поток. Это не гарантия его немедленного исполнения:
    // решение о предоставлении CPU принимает планировщик.
    // При переполнении счётчика системная функция вернёт ошибку.
    static void post(Handle h) {
#ifdef _WIN32
        if (!ReleaseSemaphore(h, 1, nullptr)) fail("ReleaseSemaphore");
#else
        if (sem_post(h) == -1) fail("sem_post");
#endif
    }
    // Системное имя нужно для снятия регистрации в Linux.
    // sem_ — собственный семафор данного экземпляра, а не семафор адресата.
    std::string name_;
    Handle sem_;
public:
    // Open once, reuse for frequent notifications. Reconnect after receiver restart.
    // Target — дескриптор для многократной отправки одному получателю.
    // Полезен для ИНС на 100–1000 Гц: не открываем объект по имени
    // на каждом цикле. После перезапуска адресата необходимо заново
    // открыть Target; старый дескриптор не перенаправляется автоматически.
    class Target {
        Handle h_;
    public:
        explicit Target(const std::string& n) : h_(open(n)) {}
        ~Target() { close(h_); }
        Target(const Target&) = delete;
        Target& operator=(const Target&) = delete;
        void notify() const { post(h_); }
    };

    // Регистрация владельца: создаём семафор с нулевым счётчиком.
    // Поэтому первый wait() блокируется до поступления уведомления.
    // Ошибка при существующем имени защищает от двойной регистрации.
    explicit TaskNotify(const std::string& n) : name_(name(n)) {
#ifdef _WIN32
        // Win32: nullptr — стандартные атрибуты безопасности;
        // 0 — первоначальное значение; LONG_MAX — максимальный счётчик.
        // CreateSemaphore может открыть существующий объект, поэтому
        // обязательно проверяем ERROR_ALREADY_EXISTS.
        sem_ = CreateSemaphoreA(nullptr, 0, LONG_MAX, name_.c_str());
        if (!sem_) fail("CreateSemaphore");
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            close(sem_);
            throw std::runtime_error("Task already registered: " + n);
        }
#else
        // POSIX: O_CREAT создаёт, O_EXCL требует нового имени,
        // 0600 предоставляет доступ владельцу (обычно один пользователь).
        // Последний аргумент 0 — начальное значение счётчика.
        sem_ = sem_open(name_.c_str(), O_CREAT | O_EXCL, 0600, 0);
        if (sem_ == SEM_FAILED) fail("sem_open owner");
#endif
    }
    // Нормальное завершение снимает регистрацию.
    // Linux: sem_unlink удаляет имя, sem_close закрывает дескриптор;
    // сам объект существует, пока открыты ссылки на него.
    // При аварийном завершении имя может остаться в /dev/shm.
    // Windows освобождает объект после закрытия последнего HANDLE.
    ~TaskNotify() {
#ifndef _WIN32
        sem_unlink(name_.c_str());
#endif
        close(sem_);
    }
    TaskNotify(const TaskNotify&) = delete;
    TaskNotify& operator=(const TaskNotify&) = delete;

    // Простой вариант отправки: открыть Target, дать уведомление,
    // закрыть временный дескриптор в деструкторе Target.
    // Для частой отправки предпочтительнее постоянный Target.
    void notify(const std::string& target) const { Target(target).notify(); }
    // Бесконечное блокирующее ожидание.
    // Если счётчик > 0, уменьшается на 1 и вызов возвращается сразу.
    // Если счётчик == 0, поток перестаёт претендовать на CPU до события.
    // Блокируется именно вызывающий поток, а не все потоки процесса.
    void wait() const {
#ifdef _WIN32
        if (WaitForSingleObject(sem_, INFINITE) != WAIT_OBJECT_0)
            fail("WaitForSingleObject");
#else
        // EINTR означает, что ожидание прервано сигналом Linux.
        // Повторяем ожидание; остальные ошибки передаём вызывающему коду.
        while (sem_wait(sem_) == -1) {
            if (errno != EINTR) fail("sem_wait");
        }
#endif
    }
    // Ограниченное ожидание: true — одно уведомление получено,
    // false — срок истёк; системные ошибки приводят к исключению.
    // timeout_ms задаётся в миллисекундах, ноль — неблокирующая проверка.
    bool wait(std::uint32_t timeout_ms) const {
#ifdef _WIN32
        if (timeout_ms == INFINITE)
            throw std::invalid_argument("Use wait() for infinite wait");
        // Windows принимает относительное время ожидания в миллисекундах.
        // WAIT_OBJECT_0 и WAIT_TIMEOUT являются нормальными результатами.
        const auto r = WaitForSingleObject(sem_, timeout_ms);
        if (r == WAIT_OBJECT_0) return true;
        if (r == WAIT_TIMEOUT) return false;
        fail("WaitForSingleObject");
        return false;
#else
        if (timeout_ms == 0) return tryWait();
        // sem_timedwait использует абсолютный момент CLOCK_REALTIME,
        // а не относительную длительность. Прибавляем миллисекунды к
        // текущему времени и нормализуем поле наносекунд.
        // Коррекция системных часов может повлиять на длительность ожидания.
        timespec deadline{};
        if (clock_gettime(CLOCK_REALTIME, &deadline) == -1) fail("clock_gettime");
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += static_cast<long>(timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000L;
        }
        // При EINTR используем тот же deadline: не начинаем отсчёт заново.
        while (sem_timedwait(sem_, &deadline) == -1) {
            if (errno == ETIMEDOUT) return false;
            if (errno != EINTR) fail("sem_timedwait");
        }
        return true;
#endif
    }
    // Неблокирующая проверка. При наличии уведомления она также уменьшает
    // счётчик; это не просто просмотр состояния семафора.
    // EAGAIN означает, что ожидающих уведомлений нет.
    bool tryWait() const {
#ifdef _WIN32
        return wait(0);
#else
        while (sem_trywait(sem_) == -1) {
            if (errno == EAGAIN) return false;
            if (errno != EINTR) fail("sem_trywait");
        }
        return true;
#endif
    }
};
