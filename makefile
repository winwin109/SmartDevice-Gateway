all: server client

server : server.cpp message_parser.cpp protocol.cpp device_manager.cpp
	g++ -o server server.cpp message_parser.cpp protocol.cpp device_manager.cpp -lpthread -ljsoncpp -lmysqlclient

client : client.cpp protocol.cpp
	g++ -o client client.cpp protocol.cpp -lpthread -ljsoncpp

thread_pool_test : thread_pool_test.cpp thread_pool.cpp thread_pool.h business_task.h protocol.h
	g++ -std=c++17 -pthread -o thread_pool_test thread_pool_test.cpp thread_pool.cpp

clean:
	rm -rf server client thread_pool_test *.o