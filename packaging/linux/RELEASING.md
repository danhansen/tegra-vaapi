# Publishing driver packages

## Release

A release tag is the version source. For example, after pushing the intended
commit to your GitHub repository, release version 0.1.0 with:

```sh
git tag -a v0.1.0 -m 'Release 0.1.0'
git push origin v0.1.0
```

Main-branch pushes and pull requests run the build matrix. A pushed
`vMAJOR.MINOR.PATCH` tag also attaches the four installable packages to a
GitHub Release. The repository's **Actions → General** settings must allow
the workflow to write release contents. An ordinary build uses version
0.0.0 and does not publish.

### Enable signed repositories once

1. Under **Settings → Pages**, choose **GitHub Actions** as the source.
2. Create a dedicated OpenPGP RSA signing key or signing subkey for this
   repository. Keep an offline backup. Configure an Actions secret named
   `PACKAGE_SIGNING_KEY` with its ASCII-armored secret export, usable
   noninteractively. Put the **full primary fingerprint** in the repository
   variable `PACKAGE_SIGNING_FINGERPRINT`. Publish that fingerprint separately
   for installers. Protect release tags and restrict who can change workflows.
3. For a custom Pages domain or site path, set the repository variable
   `PACKAGE_REPO_URL` to its HTTPS base URL, without a trailing slash.
   The default is `https://OWNER.github.io/REPO`.

A configured tag build signs the RPMs, generates signed DNF and APT
metadata, preserves previous packages on the `gh-pages` branch, and deploys
that tree with GitHub Pages. Allow the workflow to update that branch.
Each target release has its own index. Without the fingerprint variable,
the workflow publishes the four downloadable packages only. Configure signing
before tagging a version intended for the repositories. Bump the version
for a changed package.
