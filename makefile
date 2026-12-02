all: server client

server_sources = server.cpp message_parser.cpp protocol.cpp device_manager.cpp thread_pool.cpp mysql_connection_pool.cpp mysql_connection.cpp
server: $(server_sources) server.h business_task.h device_manager.h thread_pool.h mysql_connection_pool.h mysql_connection.h
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -pthread $$(mysql_config --cflags) -o $@ $(server_sources) $(LDFLAGS) -ljsoncpp $$(mysql_config --libs) $(LDLIBS)

client : client.cpp protocol.cpp
	g++ -o client client.cpp protocol.cpp -lpthread -ljsoncpp

thread_pool_test : thread_pool_test.cpp thread_pool.cpp thread_pool.h business_task.h protocol.h
	g++ -std=c++17 -pthread -o thread_pool_test thread_pool_test.cpp thread_pool.cpp

thread_pool_integration_test : thread_pool_integration_test.cpp protocol.cpp protocol.h
	g++ -std=c++17 -pthread -o thread_pool_integration_test thread_pool_integration_test.cpp protocol.cpp

mysql_connection_test: mysql_connection_test.cpp mysql_connection.cpp mysql_connection.h
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -Wall -Wextra $$(mysql_config --cflags) -o $@ mysql_connection_test.cpp mysql_connection.cpp $(LDFLAGS) $$(mysql_config --libs) $(LDLIBS)

mysql_connection_pool_test: mysql_connection_pool_test.cpp mysql_connection_pool.cpp mysql_connection_pool.h mysql_connection.cpp mysql_connection.h
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -Wall -Wextra -pthread $$(mysql_config --cflags) -o $@ mysql_connection_pool_test.cpp mysql_connection_pool.cpp mysql_connection.cpp $(LDFLAGS) -Wl,--wrap=mysql_real_connect,--wrap=mysql_close,--wrap=pthread_cond_timedwait,--wrap=pthread_cond_clockwait $$(mysql_config --libs) $(LDLIBS)

clean:
	rm -rf server client thread_pool_test thread_pool_integration_test mysql_connection_test mysql_connection_pool_test *.o
