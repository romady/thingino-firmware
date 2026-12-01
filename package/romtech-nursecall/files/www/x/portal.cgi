#!/bin/sh
printf 'Status: 302 Found\r\nLocation: http://172.16.0.1/\r\nCache-Control: no-store\r\nContent-Type: text/html\r\n\r\n<a href="http://172.16.0.1/">NurseCall setup</a>\n'
