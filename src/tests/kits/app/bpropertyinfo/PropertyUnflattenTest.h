/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef PROPERTY_UNFLATTEN_TEST_H
#define PROPERTY_UNFLATTEN_TEST_H


#include "../common.h"


class PropertyUnflattenTest : public TestCase {
public:
								PropertyUnflattenTest(
									std::string name = "");

			void				TooManyCommands();
			void				TooManyCompoundTypes();
			void				NegativeValueCount();
			void				ForgetsArraysItDoesNotOwn();
			void				DoesNotLeak();
			void				TruncatedList();
			void				UnterminatedString();
			void				HugePropertyCount();

	static	Test*				Suite();
};


#endif	// PROPERTY_UNFLATTEN_TEST_H
