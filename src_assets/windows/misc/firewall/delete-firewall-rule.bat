@echo off

rem Remove the fixed-port rules.
netsh advfirewall firewall delete rule name="Caracal TCP 9411-9412"
netsh advfirewall firewall delete rule name="Caracal UDP 9413-9415"

rem Remove broad rules created by earlier Caracal and Sunshine installers.
netsh advfirewall firewall delete rule name="Caracal"
netsh advfirewall firewall delete rule name="Sunshine"
