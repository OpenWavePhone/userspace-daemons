%{load:%{_ow_macros}}
%global debug_package %{nil}
%global __os_install_post %{nil}
%global _build_id_links none
Name:           openwave-promptd
Version:        %{_ow_version}
Release:        %{_ow_release}
Summary:        OpenWave prompt service
License:        MIT
AutoReqProv:    no
Requires:       openwave-platform
Requires:       openwave-filesystem
Requires:       openwave-runtime

%description
promptd is the user-session service (org.openwave.Prompt) that validates and
sequences dialog requests. It runs as the session user under the systemd user
manager; the shell renders the dialogs.

%install
cp -a %{_ow_stage}/. %{buildroot}/

%files
%dir %attr(0755,root,root) %{_ow_servicedir com.openwave.promptd}
%dir %attr(0755,root,root) %{_ow_servicedir com.openwave.promptd}/bin
%attr(0755,root,root) %{_ow_servicedir com.openwave.promptd}/bin/promptd
%attr(0644,root,root) %{_ow_userunitdir}/com.openwave.promptd.service
%attr(0644,root,root) %{_ow_userpresetdir}/50-com.openwave.promptd.preset
%attr(0644,root,root) /usr/share/dbus-1/services/org.openwave.Prompt.service

%post
%ow_user_service_post com.openwave.promptd.service

%preun
%ow_user_service_preun com.openwave.promptd.service
