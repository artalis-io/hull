cd /c/probe/na || exit 1
for t in cosmo402 cosmo; do PATH=$PATH:/c/probe/$t/bin cosmocc -O0 -o pid-$t.com /c/probe/na/pid.c 2>&1 | tail -3; done
for t in cosmo402 cosmo; do
  echo "===== $t"; ./pid-$t.com
  echo "independent process (started by cmd start, not a child):"; rm -f /c/probe/na/ind.txt
  cmd //c "start /b C:\\probe\\na\\pid-$t.com child C:/probe/na/ind.txt" ; sleep 3; read cp wp < /c/probe/na/ind.txt; echo "  recorded cosmo=$cp win32=$wp"
  ./pid-$t.com check $cp $wp alive
  taskkill //F //PID $wp >/dev/null 2>&1; sleep 2
  ./pid-$t.com check $cp $wp dead
done
