#define SDA_PIN 16
#define SCL_PIN 17
#define PCF_ADDR 0x20

void writePCF(byte value) {
  Wire.beginTransmission(PCF_ADDR);
  Wire.write(value);
  Wire.endTransmission();
}

void setup() {
  Serial.begin(115200);
  Wire.begin(SDA_PIN, SCL_PIN);

  // همه خروجی‌ها در ابتدا HIGH
  writePCF(0xFF);

  Serial.println("PCF8574 output test");
}

void loop() {

  for (int i = 0; i < 8; i++) {

    byte value = 0xFF;

    // فقط پایه موردنظر LOW شود
    bitClear(value, i);

    writePCF(value);

    Serial.print("P");
    Serial.print(i);
    Serial.println(" = LOW");

    delay(1000);

    // دوباره همه HIGH
    writePCF(0xFF);

    Serial.print("P");
    Serial.print(i);
    Serial.println(" = HIGH");

    delay(500);
  }
}  