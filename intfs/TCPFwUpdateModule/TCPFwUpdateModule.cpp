/*
 * Copyright (C) 2024 CNPEM (cnpem.br)
 * Author: Guilherme Ricioli <guilherme.ricioli@lnls.br>
 */

#include "TCPFwUpdateModule.hpp"

#include "bootutil/bootutil.h"

#define TIME_UNTIL_RESET_FW_UPDATE  5s

/* Defined in bootloader/secondary_bd.cpp */
mbed::BlockDevice *get_secondary_bd(void);

enum fw_type_t {
    FW_UPDATE_APP  = 1,
    FW_UPDATE_BOOT = 2
};

struct fw_info_t {
    uint8_t  fw_type;
    uint8_t  version[3];
    uint32_t size;
    uint32_t checksum;
};

static uint32_t compute_bd_checksum(mbed::BlockDevice *bd, uint32_t size,
                                    uint8_t *buff, uint32_t buff_size) {
    uint32_t checksum = 0;
    uint32_t offset = 0;

    while (offset < size) {
        uint32_t read_len = (size - offset < buff_size) ?
                            (size - offset) : buff_size;
        int status = bd->read(buff, offset, read_len);
        assert(status == 0);

        for (uint32_t i = 0; i < read_len; i++) {
            checksum += buff[i];
        }
        offset += read_len;
    }

    return checksum;
}

TCPFwUpdateModule::TCPFwUpdateModule(
    EthernetInterface *p_net, uint16_t port, int timeout, const char terminator,
    const uint8_t max_cmd_len,
    /* Module params */
    osPriority priority, uint32_t stack_size, unsigned char *stack_mem,
    const char *name)
    : Module(priority, stack_size, stack_mem, name), _p_net(p_net), _port(port),
      _timeout(timeout), _terminator(terminator),
      _max_cmd_len(max_cmd_len) {
    int status;

    _p_bd = get_secondary_bd();
    assert(_p_bd != NULL);

    status = _p_bd->init();
    assert(status == 0);

    /* Minimum write granularity: 32B on STM32H743, 256B on LPC1768 */
    _prog_size = _p_bd->get_program_size();
    assert(_prog_size > 0);

    _p_page_buff = new uint8_t[_prog_size];
    assert(_p_page_buff != NULL);

    /* Reserve the last sector for the MCUboot swap trailer */
    bd_size_t slot_size = _p_bd->size();
    bd_size_t last_sector_size = _p_bd->get_erase_size(slot_size - 1);
    assert(slot_size > last_sector_size);

    _max_img_size = (uint32_t)(slot_size - last_sector_size);
}

TCPFwUpdateModule::~TCPFwUpdateModule() {
    int status = _p_bd->deinit();
    assert(status == 0);

    delete[] _p_page_buff;
}

void TCPFwUpdateModule::_task() {
    nsapi_error_t nsapi_status;
    TCPSocket server;
    enum fw_upd_state_t { IDLE, RECEIVE_BIN };
    fw_upd_state_t fw_upd_state = IDLE;
    fw_info_t fw_info;

    server.set_blocking(true);

    nsapi_status = server.open(_p_net);
    debug("[TCPFwUpdateModule::_task] server.open rc: %d\n", nsapi_status);
    assert(nsapi_status == NSAPI_ERROR_OK);

    nsapi_status = server.bind(_port);
    debug("[TCPFwUpdateModule::_task] server.bind rc: %d\n", nsapi_status);
    assert(nsapi_status == NSAPI_ERROR_OK);

    nsapi_status = server.listen(1);
    debug("[TCPFwUpdateModule::_task] server.listen rc: %d\n", nsapi_status);
    assert(nsapi_status == NSAPI_ERROR_OK);

    while (true) {
        TCPSocket *p_client;
        uint32_t page_buff_count = 0;
        uint32_t fw_flashed_count = 0;

        /* Blocking */
        do {
            ThisThread::sleep_for(5s);
            p_client = server.accept(&nsapi_status);
            debug("[TCPFwUpdateModule::_task] server.accept rc: %d\n",
                  nsapi_status);
        } while (nsapi_status != NSAPI_ERROR_OK);

        SocketAddress client_addr;
        nsapi_status = p_client->getpeername(&client_addr);
        if (nsapi_status == NSAPI_ERROR_OK) {
            debug("[TCPFwUpdateModule::_task] client_addr.get_ip_address: %s\n",
                  client_addr.get_ip_address());
            debug("[TCPFwUpdateModule::_task] client_addr.get_port: %u\n",
                  client_addr.get_port());
        } else {
            debug("[TCPFwUpdateModule::_task] p_client->getpeername rc: %d\n",
                  nsapi_status);
        }

        p_client->set_timeout(_timeout);

        while (true) {
            nsapi_size_or_error_t count;
            char buff[_max_cmd_len + 1];
            char *tok = NULL, *saveptr = NULL;
            bool reset_req = false;

            memset(buff, 0, sizeof(buff));

            /* Reads command line from TCP socket */
            uint8_t len = 0;
            while (true) {
                char c;

                count = p_client->recv(&c, 1);
                if (count <= 0) {
                    debug("[TCPFwUpdateModule::_task] p_client->recv rc: %d\n",
                          count);
                    goto nsapi_error;
                }
                assert(count == 1);

                if (c == _terminator) {
                    debug("[TCPFwUpdateModule::_task] recv buff: %s\n", buff);
                    break;
                } else if (len == _max_cmd_len) {
                    continue;
                } else {
                    buff[len++] = c;
                }
            }

            /* Processes command */
            switch (fw_upd_state) {
                case IDLE:
                    tok = strtok_r(buff, " ", &saveptr);

                    /* @UPD <FW_TYPE> <BIN_SIZE> <CHECKSUM> <MAJOR> <MINOR> <PATCH> */
                    if (tok != NULL && strcmp(tok, "@UPD") == 0) {
                        tok = strtok_r(NULL, " ", &saveptr);
                        fw_info.fw_type = (tok != NULL) ? atoi(tok) : 0;

                        tok = strtok_r(NULL, " ", &saveptr);
                        fw_info.size = (tok != NULL) ? strtoul(tok, NULL, 10) : 0;

                        tok = strtok_r(NULL, " ", &saveptr);
                        fw_info.checksum = (tok != NULL) ? strtoul(tok, NULL, 10) : 0;

                        tok = strtok_r(NULL, " ", &saveptr);
                        fw_info.version[0] = (tok != NULL) ? atoi(tok) : 0;

                        tok = strtok_r(NULL, " ", &saveptr);
                        fw_info.version[1] = (tok != NULL) ? atoi(tok) : 0;
                        fw_info.version[2] = (saveptr != NULL) ? atoi(saveptr) : 0;

                        /* MCuboot updates the application only via the 
                        secondary slot */
                        if (fw_info.fw_type == FW_UPDATE_APP &&
                            fw_info.size > 0 && fw_info.size <= _max_img_size) {
                            debug("[TCPFwUpdateModule::_task] "
                                  "fw_info.{version,fw_type,size,checksum}: "
                                  "%u.%u.%u, %u, %lu, %lu\n",
                                  fw_info.version[0], fw_info.version[1],
                                  fw_info.version[2], fw_info.fw_type,
                                  fw_info.size, fw_info.checksum);

                            /* Deletes all secondary slots (including the 
                            removal of old trailers) */
                            int status = _p_bd->erase(0, _p_bd->size());
                            debug("[TCPFwUpdateModule::_task] secondary slot "
                                  "erase rc: %d\n", status);
                            assert(status == 0);

                            memset(_p_page_buff, 0xFF, _prog_size);
                            page_buff_count = 0;
                            fw_flashed_count = 0;
                            fw_upd_state = RECEIVE_BIN;
                            strncpy(buff, "ACK", _max_cmd_len);
                        } else {
                            strncpy(buff, "NALL", _max_cmd_len);
                        }
                    } else {
                        strncpy(buff, "NACK", _max_cmd_len);
                    }
                    break;

                case RECEIVE_BIN:
                    tok = strtok_r(buff, " ", &saveptr);

                    /* @BIN <CHUNK_SIZE> */
                    if (tok != NULL && strcmp(tok, "@BIN") == 0) {
                        tok = strtok_r(NULL, " ", &saveptr);
                        uint16_t chunk_size = (tok != NULL) ? atoi(tok) : 0;

                        if (chunk_size > 0) {
                            if (fw_flashed_count + chunk_size > fw_info.size) {
                                fw_upd_state = IDLE;
                                strncpy(buff, "NALL", _max_cmd_len);
                            } else {
                                uint16_t chunk_remain_count = chunk_size;
                                while (chunk_remain_count > 0) {
                                    uint16_t chunk_read_count;

                                    if (chunk_remain_count <=
                                        (_prog_size - page_buff_count)) {
                                        chunk_read_count = chunk_remain_count;
                                    } else {
                                        chunk_read_count =
                                            _prog_size - page_buff_count;
                                    }

                                    count = p_client->recv(
                                        &_p_page_buff[page_buff_count],
                                        chunk_read_count);
                                    if (count <= 0) {
                                        debug("[TCPFwUpdateModule::_task] "
                                              "p_client->recv rc: %d\n", count);
                                        goto nsapi_error;
                                    }

                                    page_buff_count += count;
                                    chunk_remain_count -= count;

                                    if (fw_flashed_count + page_buff_count ==
                                        fw_info.size ||
                                        page_buff_count == _prog_size) {
                                        /* Offset relative to the start of the
                                        secondary slot */
                                        int status = _p_bd->program(
                                            _p_page_buff, fw_flashed_count,
                                            _prog_size);
                                        debug("[TCPFwUpdateModule::_task] "
                                              "block flashed at offset 0x%08lX (rc=%d)\n",
                                              fw_flashed_count, status);
                                        assert(status == 0);

                                        fw_flashed_count += page_buff_count;
                                        memset(_p_page_buff, 0xFF, _prog_size);
                                        page_buff_count = 0;
                                    }
                                }
                                strncpy(buff, "ACK", _max_cmd_len);
                            }
                        } else {
                            strncpy(buff, "NALL", _max_cmd_len);
                        }

                    /* @STP */
                    } else if (tok != NULL && strcmp(tok, "@STP") == 0) {
                        fw_upd_state = IDLE;
                        strncpy(buff, "ACK", _max_cmd_len);

                    /* @VAL */
                    } else if (tok != NULL && strcmp(tok, "@VAL") == 0) {
                        uint32_t fw_flashed_checksum = compute_bd_checksum(
                            _p_bd, fw_flashed_count, _p_page_buff, _prog_size);
                        debug("[TCPFwUpdateModule::_task] "
                              "fw_flashed_checksum: %lu\n", fw_flashed_checksum);

                        memset(_p_page_buff, 0xFF, _prog_size);
                        page_buff_count = 0;

                        if (fw_flashed_count == fw_info.size &&
                            fw_flashed_checksum == fw_info.checksum) {
                            /* Mark secondary slot as peding swap on next boot */
                            int boot_rc = boot_set_pending(0);
                            debug("[TCPFwUpdateModule::_task] "
                                  "boot_set_pending rc: %d\n", boot_rc);

                            if (boot_rc == 0) {
                                reset_req = true;
                                strncpy(buff, "ACK", _max_cmd_len);
                            } else {
                                strncpy(buff, "NACK", _max_cmd_len);
                            }
                        } else {
                            strncpy(buff, "NACK", _max_cmd_len);
                        }

                        fw_upd_state = IDLE;
                    } else {
                        strncpy(buff, "NACK", _max_cmd_len);
                    }
                    break;
            }

            /* Writes response to TCP socket */
            count = p_client->send(buff, strlen(buff));
            if (count < 0) {
                debug("[TCPFwUpdateModule::_task] p_client->send rc: %d\n", count);
                goto nsapi_error;
            }
            debug("[TCPFwUpdateModule::_task] send buff: %s\n", buff);

            count = p_client->send(&_terminator, 1);
            if (count < 0) {
                debug("[TCPFwUpdateModule::_task] p_client->send rc: %d\n", count);
                goto nsapi_error;
            }

            if (reset_req) {
                debug("[TCPFwUpdateModule::_task] Resetting target\n");
                ThisThread::sleep_for(TIME_UNTIL_RESET_FW_UPDATE);
                system_reset();
            }
        }

nsapi_error:
        nsapi_status = p_client->close();
        debug("[TCPFwUpdateModule::_task] p_client->close rc: %d\n", nsapi_status);
        assert(nsapi_status == NSAPI_ERROR_OK);

        fw_upd_state = IDLE;
    }
}