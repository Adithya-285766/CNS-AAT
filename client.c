#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <windows.h>

#pragma comment(lib, "ws2_32.lib")
#define PORT 8080
#define SERVER_IP "127.0.0.1"

static int receive_line(SOCKET sock, char *buffer, int size)
{
    int i = 0;
    char ch;
    while (i < size - 1) {
        int n = recv(sock, &ch, 1, 0);
        if (n <= 0) return n;
        if (ch == '\n') break;
        if (ch != '\r') buffer[i++] = ch;
    }
    buffer[i] = '\0';
    return 1;
}

static int send_line(SOCKET sock, const char *message)
{
    char line[1200];
    int n = snprintf(line, sizeof(line), "%s\n", message);
    if (n < 0 || n >= (int)sizeof(line)) return 0;
    int sent = 0;
    while (sent < n) {
        int k = send(sock, line + sent, n - sent, 0);
        if (k <= 0) return 0;
        sent += k;
    }
    return 1;
}

DWORD WINAPI receive_messages(LPVOID arg)
{
    SOCKET sock = (SOCKET)(uintptr_t)arg;
    char message[1200];
    while (receive_line(sock, message, sizeof(message)) > 0) {
        printf("\n%s\n", message);
        printf("\n> ");
        fflush(stdout);
    }
    printf("\n[SERVER] Connection closed.\n");
    return 0;
}

static int choose_department(char *department, size_t size)
{
    int choice;
    printf("\nSelect department:\n1. ICU\n2. Emergency Ward\n3. Operation Theatre\n4. General Ward\nChoice: ");
    if (scanf("%d", &choice) != 1) return 0;
    while (getchar() != '\n') { }
    switch (choice) {
        case 1: snprintf(department, size, "ICU"); break;
        case 2: snprintf(department, size, "Emergency Ward"); break;
        case 3: snprintf(department, size, "Operation Theatre"); break;
        case 4: snprintf(department, size, "General Ward"); break;
        default: printf("Invalid department.\n"); return 0;
    }
    return 1;
}

int main(void)
{
    WSADATA wsa;
    SOCKET sock;
    struct sockaddr_in server_address;
    char department[100], name[100], registration[250];
    int role;

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        printf("Winsock initialization failed.\n"); return 1;
    }
    sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == INVALID_SOCKET) {
        printf("Socket creation failed.\n"); WSACleanup(); return 1;
    }
    memset(&server_address, 0, sizeof(server_address));
    server_address.sin_family = AF_INET;
    server_address.sin_port = htons(PORT);
    server_address.sin_addr.s_addr = inet_addr(SERVER_IP);
    if (connect(sock, (struct sockaddr *)&server_address, sizeof(server_address)) == SOCKET_ERROR) {
        printf("Unable to connect. Start the server first.\n");
        closesocket(sock); WSACleanup(); return 1;
    }

    printf("====================================\n HOSPITAL EMERGENCY ALERT CLIENT\n====================================\n");
    printf("1. Register as DOCTOR\n2. Login as HOSPITAL STAFF\nSelect role: ");
    if (scanf("%d", &role) != 1) role = 0;
    while (getchar() != '\n') { }

    if (role == 1) {
        printf("Enter doctor name: ");
        if (!fgets(name, sizeof(name), stdin)) name[0] = '\0';
        name[strcspn(name, "\r\n")] = '\0';
        if (name[0] == '\0' || !choose_department(department, sizeof(department))) {
            printf("Invalid doctor details.\n"); closesocket(sock); WSACleanup(); return 1;
        }
        snprintf(registration, sizeof(registration), "DOCTOR|%s|%s", department, name);
        if (!send_line(sock, registration)) {
            printf("Could not register with server.\n"); closesocket(sock); WSACleanup(); return 1;
        }
        printf("\nRegistered as Dr. %s (%s). Keep this window open to receive cases.\n", name, department);
        printf("Waiting for patient assignments...\n");
        char first_message[1200];
        if (receive_line(sock, first_message, sizeof(first_message)) > 0) printf("%s\n", first_message);
        HANDLE receiver = CreateThread(NULL, 0, receive_messages, (LPVOID)(uintptr_t)sock, 0, NULL);
        if (receiver) { WaitForSingleObject(receiver, INFINITE); CloseHandle(receiver); }
    } else if (role == 2) {
        if (!choose_department(department, sizeof(department))) {
            closesocket(sock); WSACleanup(); return 1;
        }
        snprintf(registration, sizeof(registration), "STAFF|%s", department);
        if (!send_line(sock, registration)) {
            printf("Could not register with server.\n"); closesocket(sock); WSACleanup(); return 1;
        }
        printf("\nStaff client registered for %s.\n", department);
        HANDLE receiver = CreateThread(NULL, 0, receive_messages, (LPVOID)(uintptr_t)sock, 0, NULL);
        if (!receiver) {
            printf("Could not start receiver thread.\n"); closesocket(sock); WSACleanup(); return 1;
        }
        CloseHandle(receiver);

        while (1) {
            char patient_id[40], patient_name[100], details[400], severity[20], packet[800];
            int age, level;
            printf("\n====================================\n REGISTER EMERGENCY CASE\n====================================\n");
            printf("Patient ID (0 to exit): ");
            if (fgets(patient_id, sizeof(patient_id), stdin) == NULL) break;
            patient_id[strcspn(patient_id, "\r\n")] = '\0';
            if (strcmp(patient_id, "0") == 0) break;
            if (patient_id[0] == '\0' || strchr(patient_id, '|')) { printf("Invalid patient ID. Do not use |.\n"); continue; }
            printf("Patient name: ");
            if (!fgets(patient_name, sizeof(patient_name), stdin)) break;
            patient_name[strcspn(patient_name, "\r\n")] = '\0';
            if (patient_name[0] == '\0' || strchr(patient_name, '|')) { printf("Invalid name. Do not use |.\n"); continue; }
            printf("Patient age: ");
            if (scanf("%d", &age) != 1 || age < 0 || age > 120) {
                printf("Enter a valid age (0-120).\n");
                while (getchar() != '\n') { }
                continue;
            }
            while (getchar() != '\n') { }
            printf("\nSeverity:\n1. CRITICAL\n2. HIGH\n3. MEDIUM\n4. LOW\nSelect: ");
            if (scanf("%d", &level) != 1) level = 0;
            while (getchar() != '\n') { }
            switch (level) {
                case 1: strcpy(severity, "CRITICAL"); break;
                case 2: strcpy(severity, "HIGH"); break;
                case 3: strcpy(severity, "MEDIUM"); break;
                case 4: strcpy(severity, "LOW"); break;
                default: printf("Invalid severity.\n"); continue;
            }
            printf("Emergency details: ");
            if (!fgets(details, sizeof(details), stdin)) break;
            details[strcspn(details, "\r\n")] = '\0';
            if (details[0] == '\0' || strchr(details, '|')) { printf("Details cannot be empty or contain |.\n"); continue; }
            snprintf(packet, sizeof(packet), "CASE|%s|%s|%s|%d|%s", severity, patient_id, patient_name, age, details);
            if (!send_line(sock, packet)) { printf("Failed to send case.\n"); break; }
            printf("[CLIENT] Case submitted. The server will assign an online doctor.\n");
        }
    } else {
        printf("Invalid role.\n");
    }

    shutdown(sock, SD_BOTH);
    closesocket(sock);
    WSACleanup();
    return 0;
}
