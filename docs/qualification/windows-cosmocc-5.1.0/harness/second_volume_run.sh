mkdir -p /v/home /v/tmp /c/probe/vc/home /c/probe/vc/tmp
for t in c402 c510; do
  for vol in C V; do
    if [ $vol = V ]; then H='V:\home'; T='V:\tmp'; else H='C:\probe\vc\home'; T='C:\probe\vc\tmp'; fi
    echo "== $t HOME/TMP on $vol:"
    ( cd /c/probe/bl-$t && export HOME="$H" TMP="$T" TEMP="$T"
      ./build/test_host --filter='host.path_covers_home_sub' 2>&1 | grep -E 'Expected|Actual|OK \]|FAILED  \] h' | sed 's/([0-9]*ns)//'
      ./build/test_db --filter='hl_cap_db.database_file_reads_are_refused' 2>&1 | grep -E 'Expected|Actual|OK \]|FAILED  \] h' | sed 's/([0-9]*ns)//' )
  done
done
