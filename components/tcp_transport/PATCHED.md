Copy of ESP-IDF 4.4.7 components/tcp_transport (overrides the IDF one in env:esp32s3_idf).
Only change: transport_ssl.c ssl_read() retries on ESP_TLS_ERR_SSL_WANT_READ/WRITE, waiting in 20 ms steps and calling the optional transport_ssl_wait_hook() (CloudCamera.cpp sends queued receipts there)
(partial TLS record) instead of returning an error that closes the WebSocket.
