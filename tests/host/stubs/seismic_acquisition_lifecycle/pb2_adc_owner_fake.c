#include "pb2_uart_bridge.h"

bool host_pb2_owns_adc;

bool pb2_uart_bridge_is_beagle_adc_owner(void)
{
    return host_pb2_owns_adc;
}
