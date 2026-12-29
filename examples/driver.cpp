// Демонстрация пользовательского драйвера измерителя.
// Запустите ins раньше driver. В реальном приложении вместо Enter
// здесь было бы блокирующее получение пакета от UART, USB и т. п.
#include "TaskNotify.h"
#include <iostream>

int main() try {
    // Регистрируем собственное имя. Оно нужно, если другие процессы
    // захотят уведомить драйвер. В этом примере обратного ответа нет.
    TaskNotify task("DRIVER");
    // Открываем семафор получателя один раз до начала рабочего цикла.
    // Если INS не запущен, конструктор сообщит об ошибке.
    TaskNotify::Target ins("INS"); // receiver must be started first
    std::cout << "DRIVER registered. Press Enter to notify INS.\n";
    // Пять итераций позволяют обеим программам завершиться штатно
    // после демонстрации. getline блокирует драйвер до нажатия Enter.
    for (int i = 1; i <= 5; ++i) {
        std::string line;
        if (!std::getline(std::cin, line)) break;
        // В реальном драйвере перед этой операцией следует сохранить
        // измерения в согласованную очередь/общую память.
        // notify только увеличивает счётчик, не передавая сам пакет.
        ins.notify();
        std::cout << "Sent notification " << i << std::endl;
    }
    return 0;
// При штатном выходе или исключении RAII освобождает семафоры.
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
