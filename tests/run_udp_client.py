import sys
sys.path.insert(0, '/mnt/c/source/picowal')
sys.argv = ['udp_client.py', '127.0.0.1']
import udp_client
udp_client.PORT = 18002
udp_client.main()
