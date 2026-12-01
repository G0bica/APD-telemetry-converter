#   This is a converter for telemetry for the APD 120f (v2) to the tandem frsky 10 reciever
## The working script is found in the /src/esc_to_sport folder.
## Usage

To use this conversion protocol, you must program the ESC to be in PWM telemetry mode. Connect the ESC's telemetry pin to the rx pin on your board and the data pin from the reciever into the specified pin. The script is set up for the NodeMCU 8266 board's D2 pin, however configure it for your own board by changing the SPORT_PIN macro.

## More documentation can be found in the /docs folder
