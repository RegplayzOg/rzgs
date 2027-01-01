$ErrorActionPreference = "Stop"
$other = ".github", "tests", "docs", "README.md"

function Get-Sources([string]$commit) {
  $tree = gh api "repos/$env:GITHUB_REPOSITORY/git/trees/$commit" | ConvertFrom-Json
  if (-not $tree.tree) { throw "The files of $commit cannot be listed" }
  ($tree.tree | Where-Object { $_.path -notin $other } | ForEach-Object { "$($_.path) $($_.sha)" }) -join "`n"
}

$wanted = Get-Sources $env:GITHUB_SHA
$list = gh api "repos/$env:GITHUB_REPOSITORY/actions/artifacts?name=rzgs-windows&per_page=50" | ConvertFrom-Json
foreach ($one in $list.artifacts) {
  $run = $one.workflow_run
  if ($one.expired -or $run.head_branch -ne $env:GITHUB_REF_NAME -or (Get-Sources $run.head_sha) -ne $wanted) { continue }
  Write-Output "Built by run $($run.id) from $($run.head_sha) at $($one.created_at)"
  "run=$($run.id)" >> $env:GITHUB_OUTPUT
  exit 0
}
throw "These sources have no build yet. Start the Release workflow on this branch first."
