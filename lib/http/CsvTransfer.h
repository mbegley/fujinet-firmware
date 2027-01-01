#pragma once

struct mg_connection;
struct mg_http_message;

namespace CsvTransfer
{
bool matches(const mg_http_message &request);
void checkSession();
void guard(mg_connection *connection, mg_http_message &request);
void handle(mg_connection *connection, mg_http_message &request);
}
