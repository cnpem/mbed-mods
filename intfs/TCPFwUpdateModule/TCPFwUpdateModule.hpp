/*
 * Copyright (C) 2024 CNPEM (cnpem.br)
 * Author: Guilherme Ricioli <guilherme.ricioli@lnls.br>
 */

#ifndef TCP_FW_UPDATE_MODULE_HPP
#define TCP_FW_UPDATE_MODULE_HPP

#include "mbed.h"
#include "EthernetInterface.h"
#include "BlockDevice.h"
#include "Module.hpp"

class TCPFwUpdateModule : public Module {
public:
    TCPFwUpdateModule(
        EthernetInterface *p_net, uint16_t port, int timeout,
        const char terminator, const uint8_t max_cmd_len,
        osPriority priority, uint32_t stack_size, unsigned char *stack_mem,
        const char *name);
    ~TCPFwUpdateModule();

private:
    void _task() override;

    EthernetInterface *_p_net;
    uint16_t _port;
    int _timeout;
    const char _terminator;
    const uint8_t _max_cmd_len;

    mbed::BlockDevice *_p_bd;
    uint32_t _prog_size;
    uint8_t *_p_page_buff;
    uint32_t _max_img_size;
};

#endif /* TCP_FW_UPDATE_MODULE_HPP */