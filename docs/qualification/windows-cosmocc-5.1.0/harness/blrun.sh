rm -f /c/probe/baseline.out /c/probe/baseline.done
{ sh /c/probe/baseline.sh c402 cosmo402; sh /c/probe/baseline.sh c510 cosmo; } > /c/probe/baseline.out 2>&1
touch /c/probe/baseline.done
