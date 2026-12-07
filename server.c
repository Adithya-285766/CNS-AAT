#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <windows.h>
#include <stdint.h>

#pragma comment(lib, "ws2_32.lib")
#define PORT 8080
#define MAX_CLIENTS 20
#define MAX_DOCTORS 20
#define MAX_QUEUE 100

typedef struct {
    char department[100];
    char severity[20];
    int priority;
    char patient_id[40];
    char patient_name[100];
    int age;
    char details[400];
    SOCKET staff_socket;
    int pending_notified;
} Alert;

typedef struct {
    SOCKET socket;
    char name[100];
    char department[100];
} Doctor;

static SOCKET clients[MAX_CLIENTS];
static int client_count = 0;
static Doctor doctors[MAX_DOCTORS];
static int doctor_count = 0;
/* Separate round-robin cursor for each supported department. */
static int department_cursor[4] = {0, 0, 0, 0};

/* Queue and synchronization objects must be declared before functions use them. */
static Alert alert_queue[MAX_QUEUE];
static int queue_count = 0;
static CRITICAL_SECTION client_lock, doctor_lock, queue_lock;
static HANDLE queue_semaphore;

static int department_slot(const char *department)
{
    if (strcmp(department, "ICU") == 0) return 0;
    if (strcmp(department, "Emergency Ward") == 0) return 1;
    if (strcmp(department, "Operation Theatre") == 0) return 2;
    if (strcmp(department, "General Ward") == 0) return 3;
    return -1;
}

static void wake_pending_cases(void)
{
    int pending;
    EnterCriticalSection(&queue_lock);
    pending = queue_count;
    LeaveCriticalSection(&queue_lock);

    /* One semaphore signal per currently queued case. */
    for (int i = 0; i < pending; i++)
        ReleaseSemaphore(queue_semaphore, 1, NULL);
}

static int receive_line(SOCKET sock, char *buffer, int size)
{
    int i = 0; char ch;
    while (i < size - 1) {
        int n = recv(sock, &ch, 1, 0);
        if (n <= 0) return n;
        if (ch == '\n') break;
        if (ch != '\r') buffer[i++] = ch;
    }
    buffer[i] = '\0'; return 1;
}

static int send_line(SOCKET sock, const char *message)
{
    char line[1400];
    int length = snprintf(line, sizeof(line), "%s\n", message);
    if (length < 0 || length >= (int)sizeof(line)) return 0;
    int sent = 0;
    while (sent < length) {
        int n = send(sock, line + sent, length - sent, 0);
        if (n <= 0) return 0;
        sent += n;
    }
    return 1;
}

static int get_priority(const char *severity)
{
    if (strcmp(severity, "CRITICAL") == 0) return 1;
    if (strcmp(severity, "HIGH") == 0) return 2;
    if (strcmp(severity, "MEDIUM") == 0) return 3;
    if (strcmp(severity, "LOW") == 0) return 4;
    return 99;
}

static void add_client(SOCKET sock)
{
    EnterCriticalSection(&client_lock);
    if (client_count < MAX_CLIENTS) clients[client_count++] = sock;
    LeaveCriticalSection(&client_lock);
}

static void remove_client(SOCKET sock)
{
    EnterCriticalSection(&client_lock);
    for (int i = 0; i < client_count; i++) if (clients[i] == sock) {
        for (int j = i; j < client_count - 1; j++) clients[j] = clients[j + 1];
        client_count--; break;
    }
    LeaveCriticalSection(&client_lock);

    int doctor_removed = 0;
    EnterCriticalSection(&doctor_lock);
    for (int i = 0; i < doctor_count; i++) if (doctors[i].socket == sock) {
        printf("[DOCTOR OFFLINE] %s (%s) disconnected.\n", doctors[i].name, doctors[i].department);
        for (int j = i; j < doctor_count - 1; j++) doctors[j] = doctors[j + 1];
        doctor_count--;
        doctor_removed = 1;
        break;
    }
    LeaveCriticalSection(&doctor_lock);

    /* If this doctor was the last available doctor for pending cases,
       the worker gets another chance to process the queue. */
    if (doctor_removed) wake_pending_cases();
}

static int enqueue_alert(const Alert *alert)
{
    int added = 0;
    EnterCriticalSection(&queue_lock);
    if (queue_count < MAX_QUEUE) { alert_queue[queue_count++] = *alert; added = 1; }
    LeaveCriticalSection(&queue_lock);
    if (added) ReleaseSemaphore(queue_semaphore, 1, NULL);
    return added;
}

static int department_has_online_doctor(const char *department)
{
    int found = 0;
    EnterCriticalSection(&doctor_lock);
    for (int i = 0; i < doctor_count; i++) {
        if (strcmp(doctors[i].department, department) == 0) {
            found = 1;
            break;
        }
    }
    LeaveCriticalSection(&doctor_lock);
    return found;
}

/* Select the highest-priority case that currently has an online doctor.
   A pending case in one department must not block another department. */
static int dequeue_highest_priority(Alert *result)
{
    int best = -1;
    EnterCriticalSection(&queue_lock);

    for (int i = 0; i < queue_count; i++) {
        if (!department_has_online_doctor(alert_queue[i].department))
            continue;

        if (best < 0 || alert_queue[i].priority < alert_queue[best].priority)
            best = i;
    }

    if (best < 0) {
        LeaveCriticalSection(&queue_lock);
        return 0;
    }

    *result = alert_queue[best];
    for (int i = best; i < queue_count - 1; i++)
        alert_queue[i] = alert_queue[i + 1];
    queue_count--;
    LeaveCriticalSection(&queue_lock);
    return 1;
}

static void notify_pending_cases(void)
{
    typedef struct {
        SOCKET staff_socket;
        char patient_id[40];
        char department[100];
    } PendingNotice;

    PendingNotice notices[MAX_QUEUE];
    int notice_count = 0;

    EnterCriticalSection(&queue_lock);
    for (int i = 0; i < queue_count; i++) {
        if (!alert_queue[i].pending_notified &&
            !department_has_online_doctor(alert_queue[i].department)) {
            alert_queue[i].pending_notified = 1;
            notices[notice_count].staff_socket = alert_queue[i].staff_socket;
            snprintf(notices[notice_count].patient_id, sizeof(notices[notice_count].patient_id),
                     "%s", alert_queue[i].patient_id);
            snprintf(notices[notice_count].department, sizeof(notices[notice_count].department),
                     "%s", alert_queue[i].department);
            notice_count++;
        }
    }
    LeaveCriticalSection(&queue_lock);

    for (int i = 0; i < notice_count; i++) {
        char message[500];
        snprintf(message, sizeof(message),
                 "[SERVER] Case %s is pending: no doctor is currently online in %s. It will be retried when a doctor registers.",
                 notices[i].patient_id, notices[i].department);
        send_line(notices[i].staff_socket, message);
        printf("[PENDING] Patient %s: no online doctor in %s.\n",
               notices[i].patient_id, notices[i].department);
    }
}

/* Selects an ONLINE doctor in the same department using a department-
   specific round-robin cursor. A failed socket can be excluded for retries. */
static int socket_is_excluded(SOCKET socket, const SOCKET excluded[], int excluded_count)
{
    for (int i = 0; i < excluded_count; i++)
        if (excluded[i] == socket) return 1;
    return 0;
}

static int select_doctor(const char *department, const SOCKET excluded[],
                         int excluded_count, Doctor *selected)
{
    int slot = department_slot(department);
    if (slot < 0) return 0;

    int found = 0;
    EnterCriticalSection(&doctor_lock);

    int matching_count = 0;
    for (int i = 0; i < doctor_count; i++) {
        if (!socket_is_excluded(doctors[i].socket, excluded, excluded_count) &&
            strcmp(doctors[i].department, department) == 0)
            matching_count++;
    }

    if (matching_count > 0) {
        int wanted = department_cursor[slot] % matching_count;
        int seen = 0;

        for (int i = 0; i < doctor_count; i++) {
            if (socket_is_excluded(doctors[i].socket, excluded, excluded_count) ||
                strcmp(doctors[i].department, department) != 0)
                continue;

            if (seen == wanted) {
                *selected = doctors[i];
                department_cursor[slot] = (wanted + 1) % matching_count;
                found = 1;
                break;
            }
            seen++;
        }
    }

    LeaveCriticalSection(&doctor_lock);
    return found;
}

static void requeue_pending_alert(const Alert *alert)
{
    EnterCriticalSection(&queue_lock);
    if (queue_count < MAX_QUEUE)
        alert_queue[queue_count++] = *alert;
    else
        printf("[QUEUE ERROR] Could not requeue patient %s: queue is full.\n",
               alert->patient_id);
    LeaveCriticalSection(&queue_lock);
}

static DWORD WINAPI process_alert_queue(LPVOID arg)
{
    (void)arg;
    for (;;) {
        WaitForSingleObject(queue_semaphore, INFINITE);
        Alert current;
        if (!dequeue_highest_priority(&current)) { notify_pending_cases(); continue; }

        Doctor doctor;
        SOCKET excluded[MAX_DOCTORS];
        int excluded_count = 0;
        int delivered = 0;

        char doctor_message[1200], staff_message[700];
        snprintf(doctor_message, sizeof(doctor_message),
                 "[NEW ASSIGNED CASE] Patient ID: %s | Name: %s | Age: %d | Department: %s | Severity: %s | Priority: %d | Details: %s",
                 current.patient_id, current.patient_name, current.age, current.department,
                 current.severity, current.priority, current.details);

        /* Try each currently registered matching doctor at most once.
           This avoids losing a case if a selected doctor disconnects. */
        while (excluded_count < MAX_DOCTORS &&
               select_doctor(current.department, excluded, excluded_count, &doctor)) {
            if (send_line(doctor.socket, doctor_message)) {
                snprintf(staff_message, sizeof(staff_message),
                         "[ASSIGNMENT SUCCESS] Patient %s has been assigned to Dr. %s (%s). Severity: %s.",
                         current.patient_id, doctor.name, doctor.department, current.severity);
                send_line(current.staff_socket, staff_message);
                printf("[ASSIGNED] Patient %s -> Dr. %s (%s), severity %s, priority %d.\n",
                       current.patient_id, doctor.name, doctor.department, current.severity, current.priority);
                delivered = 1;
                break;
            }
            excluded[excluded_count++] = doctor.socket;
            printf("[DELIVERY RETRY] Dr. %s (%s) could not receive patient %s. Trying another doctor.\n",
                   doctor.name, doctor.department, current.patient_id);
        }

        if (!delivered) {
            char pending[500];
            snprintf(pending, sizeof(pending),
                     "[SERVER] Case %s is pending: no reachable doctor is currently online in %s. It will be retried when a doctor becomes available.",
                     current.patient_id, current.department);
            send_line(current.staff_socket, pending);
            printf("[PENDING] Patient %s remains queued for %s.\n",
                   current.patient_id, current.department);
            current.pending_notified = 0;
            requeue_pending_alert(&current);
        }
    }
    return 0;
}

static DWORD WINAPI handle_client(LPVOID arg)
{
    SOCKET sock = (SOCKET)(uintptr_t)arg;
    char registration[300];
    if (receive_line(sock, registration, sizeof(registration)) <= 0) goto disconnect;

    if (strncmp(registration, "DOCTOR|", 7) == 0) {
        char *department = registration + 7;
        char *separator = strchr(department, '|');
        if (!separator) { send_line(sock, "Invalid doctor registration."); goto disconnect; }
        *separator++ = '\0';
        if (department[0] == '\0' || separator[0] == '\0') { send_line(sock, "Doctor name and department are required."); goto disconnect; }
        EnterCriticalSection(&doctor_lock);
        if (doctor_count >= MAX_DOCTORS) {
            LeaveCriticalSection(&doctor_lock); send_line(sock, "Doctor limit reached."); goto disconnect;
        }
        doctors[doctor_count].socket = sock;
        snprintf(doctors[doctor_count].department, sizeof(doctors[doctor_count].department), "%s", department);
        snprintf(doctors[doctor_count].name, sizeof(doctors[doctor_count].name), "%s", separator);
        doctor_count++;
        LeaveCriticalSection(&doctor_lock);
        printf("[DOCTOR ONLINE] %s registered in %s.\n", separator, department);
        send_line(sock, "[SERVER] Doctor registration successful. You are now available for case assignments.");
        /* Retry pending cases whenever a doctor registers. */
        wake_pending_cases();
        while (receive_line(sock, registration, sizeof(registration)) > 0) {
            if (strcmp(registration, "QUIT") == 0) break;
        }
    } else if (strncmp(registration, "STAFF|", 6) == 0) {
        char department[100];
        snprintf(department, sizeof(department), "%s", registration + 6);
        if (department[0] == '\0' || strchr(department, '|')) { send_line(sock, "Invalid staff department."); goto disconnect; }
        printf("[STAFF CONNECTED] Department: %s.\n", department);
        send_line(sock, "[SERVER] Staff connection successful. You can submit patient cases.");
        char incoming[1000];
        while (receive_line(sock, incoming, sizeof(incoming)) > 0) {
            if (strncmp(incoming, "CASE|", 5) != 0) { send_line(sock, "[SERVER] Invalid message format."); continue; }
            char copy[1000];
            snprintf(copy, sizeof(copy), "%s", incoming + 5);
            char *parts[5];
            char *cursor = copy;
            int valid = 1;
            for (int i = 0; i < 4; i++) {
                parts[i] = cursor;
                char *bar = strchr(cursor, '|');
                if (!bar) { valid = 0; break; }
                *bar = '\0'; cursor = bar + 1;
            }
            parts[4] = cursor;
            if (!valid || !parts[0][0] || !parts[1][0] || !parts[2][0] || !parts[4][0]) {
                send_line(sock, "[SERVER] Invalid case details. Please submit again."); continue;
            }
            int age = atoi(parts[3]);
            int priority = get_priority(parts[0]);
            if (priority == 99 || age < 0 || age > 120) {
                send_line(sock, "[SERVER] Invalid severity or patient age."); continue;
            }
            Alert alert;
            memset(&alert, 0, sizeof(alert));
            snprintf(alert.department, sizeof(alert.department), "%s", department);
            snprintf(alert.severity, sizeof(alert.severity), "%s", parts[0]);
            alert.priority = priority;
            snprintf(alert.patient_id, sizeof(alert.patient_id), "%s", parts[1]);
            snprintf(alert.patient_name, sizeof(alert.patient_name), "%s", parts[2]);
            alert.age = age;
            snprintf(alert.details, sizeof(alert.details), "%s", parts[4]);
            alert.staff_socket = sock;
            if (enqueue_alert(&alert)) {
                printf("[QUEUED] Patient %s from %s, severity %s (priority %d).\n", alert.patient_id, department, alert.severity, priority);
                send_line(sock, "[SERVER] Patient case accepted into the priority queue.");
            } else {
                send_line(sock, "[SERVER] Priority queue is full. Case rejected; please retry.");
            }
        }
    } else {
        send_line(sock, "Unknown client role. Reconnect and select Doctor or Staff.");
    }

disconnect:
    remove_client(sock);
    closesocket(sock);
    printf("[CLIENT DISCONNECTED]\n");
    return 0;
}

int main(void)
{
    WSADATA wsa;
    SOCKET server_socket, client_socket;
    struct sockaddr_in server_address, client_address;
    InitializeCriticalSection(&client_lock);
    InitializeCriticalSection(&doctor_lock);
    InitializeCriticalSection(&queue_lock);

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { printf("Winsock initialization failed.\n"); return 1; }
    queue_semaphore = CreateSemaphore(NULL, 0, MAX_QUEUE * 2, NULL);
    if (!queue_semaphore) { printf("Could not create queue semaphore.\n"); WSACleanup(); return 1; }
    HANDLE worker = CreateThread(NULL, 0, process_alert_queue, NULL, 0, NULL);
    if (!worker) { printf("Could not start queue worker.\n"); CloseHandle(queue_semaphore); WSACleanup(); return 1; }
    CloseHandle(worker);

    server_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (server_socket == INVALID_SOCKET) { printf("Socket creation failed.\n"); return 1; }
    memset(&server_address, 0, sizeof(server_address));
    server_address.sin_family = AF_INET;
    server_address.sin_addr.s_addr = INADDR_ANY;
    server_address.sin_port = htons(PORT);
    if (bind(server_socket, (struct sockaddr *)&server_address, sizeof(server_address)) == SOCKET_ERROR) {
        printf("Bind failed. Port %d may already be in use.\n", PORT); closesocket(server_socket); return 1;
    }
    if (listen(server_socket, MAX_CLIENTS) == SOCKET_ERROR) { printf("Listen failed.\n"); closesocket(server_socket); return 1; }
    printf("====================================\n HOSPITAL EMERGENCY ALERT SERVER\n====================================\n");
    printf("Server listening on port %d.\n", PORT);
    printf("Priority queue capacity: %d cases.\n", MAX_QUEUE);
    printf("Waiting for doctor and staff clients...\n");

    for (;;) {
        int address_length = sizeof(client_address);
        client_socket = accept(server_socket, (struct sockaddr *)&client_address, &address_length);
        if (client_socket == INVALID_SOCKET) continue;
        EnterCriticalSection(&client_lock);
        if (client_count >= MAX_CLIENTS) {
            LeaveCriticalSection(&client_lock); send_line(client_socket, "Server is full."); closesocket(client_socket); continue;
        }
        clients[client_count++] = client_socket;
        LeaveCriticalSection(&client_lock);
        HANDLE thread = CreateThread(NULL, 0, handle_client, (LPVOID)(uintptr_t)client_socket, 0, NULL);
        if (thread) CloseHandle(thread);
        else { remove_client(client_socket); closesocket(client_socket); }
    }
    return 0;
}
