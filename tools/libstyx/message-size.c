/* Copyright (c) 2026 bhgv
 * EN: Keep the default Styx buffers and grow all three wire buffers on a large version handshake.
 * RU: Сохранять обычные буферы Styx и увеличивать их при согласовании крупных сообщений.
 */


/* EN/RU: See styxserver.h. / См. styxserver.h. */
int styxsetmsize(Styxserver *server, uint ceiling)
{
    if (server == nil || server->ftab == nil || server->clients != nil ||
        ceiling < STYX_MIN_MSIZE || ceiling > STYX_MAX_MSIZE)
    {
        return 0;
    }
    server->maxmsize = ceiling;
    return 1;
}


/* EN: Return the local ceiling selected for server or the historical default.
 * RU: Вернуть выбранный предел сервера или обычное значение по умолчанию. */
static uint styxmessageceiling(const Styxserver *server)
{
    return server != nil && server->maxmsize ? server->maxmsize : MSGMAX;
}


/* EN: Return the allocated capacity in bytes of each message buffer on client.
 * RU: Вернуть выделенный размер каждого буфера сообщений клиента в байтах. */
static uint styxmessagecapacity(const Client *client)
{
    return client->largecap ? client->largecap : MSGMAX;
}


/* EN: Borrow the input space through the next buffer growth or teardown.
 * RU: Заимствовать входной буфер до следующего увеличения либо закрытия. */
static char *styxmessageinput(Client *client)
{
    return client->large ? client->large : client->msg;
}


/* EN: Borrow the read callback's data space through reply encoding.
 * RU: Заимствовать буфер для колбэка чтения до кодирования ответа. */
static char *styxmessagedata(Client *client)
{
    return client->large ? client->large + client->largecap : client->data;
}


/* EN: Grow client buffers to a validated complete message size. Preserve
 * incoming buffered bytes and leave client untouched on allocation failure.
 * Only the dispatch owner calls this after interpreting the version string.
 * RU: Увеличить буферы клиента до проверенного размера сообщения. Сохранить
 * принятые байты и старые буферы при отказе выделения. Вызывать у владельца
 * после разбора строки версии. */
static int styxmessagegrow(Client *client, uint size)
{
    char *large;
    if (size <= styxmessagecapacity(client))
    {
        return 1;
    }
    large = malloc(3U * size);
    if (large == nil)
    {
        return 0;
    }
    memmove(large, styxmessageinput(client), client->nread);
    free(client->large);
    client->large = large;
    client->largecap = size;
    return 1;
}
