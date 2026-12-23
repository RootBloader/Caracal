@echo off

rem Get Caracal root directory
for %%I in ("%~dp0\..") do set "ROOT_DIR=%%~fI"

set "RULE_NAME_TCP=Caracal TCP 9411-9412"
set "RULE_NAME_UDP=Caracal UDP 9413-9415"
set "PROGRAM_BIN=%ROOT_DIR%\Caracal.exe"

rem Replace broad or stale rules with the five fixed Caracal ports.
netsh advfirewall firewall delete rule name="%RULE_NAME_TCP%"
netsh advfirewall firewall delete rule name="%RULE_NAME_UDP%"
netsh advfirewall firewall delete rule name="Caracal"
netsh advfirewall firewall delete rule name="Sunshine"

netsh advfirewall firewall add rule name="%RULE_NAME_TCP%" dir=in action=allow protocol=tcp localport=9411-9412 program="%PROGRAM_BIN%" enable=yes
netsh advfirewall firewall add rule name="%RULE_NAME_UDP%" dir=in action=allow protocol=udp localport=9413-9415 program="%PROGRAM_BIN%" enable=yes
