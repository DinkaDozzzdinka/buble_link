#pragma once

constexpr int DEVICE_ID = 1;  // Для второй ESP32 поставь 2

constexpr char WIFI_SSID[] = "iPhone (Диана)";
constexpr char WIFI_PASSWORD[] = "DianaN2167";

constexpr char MQTT_GROUP[] = "team123-c42e923e517df1b8";
constexpr char MQTT_HOST[] = "broker.hivemq.com";
constexpr unsigned int MQTT_PORT = 1883;

constexpr int LIGHT_BUTTON_PIN = 25;
constexpr int BUBBLE_BUTTON_PIN = 26;
constexpr int LED_PIN = 23;
constexpr int SERVO_PIN = 18;
constexpr int MOTOR_PIN = 17;
constexpr int LED_COUNT = 8;

constexpr int CLOSED_POSITION = 0;
constexpr int OPEN_POSITION = 180;